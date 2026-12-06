// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/video_decoder.hpp"
#include "selenis/audio.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace selenis {
class VideoAudioOutput;
using VideoHandle = std::uint64_t;
enum class VideoState { playing, paused, completed, failed };
enum class VideoCompletionReason { eof, skipped, failed };
enum class VideoClockSource { owner_frame, display };
enum class VideoAudioMode { prepared_pcm, decode_on_consumer };
struct VideoPlaybackOptions {
    bool loop = false;
    bool allow_skip = true;
    std::int32_t gain = 1000;
    VideoClockSource clock_source = VideoClockSource::owner_frame;
};
struct VideoServiceLimits {
    std::size_t max_tracks = 32;
    std::size_t max_pending_frames = 256;
    std::size_t max_image_bytes = 96 * 1024 * 1024;
    std::size_t max_pcm_bytes = 4 * 1024 * 1024;
    std::size_t max_units_per_tick = 4096;
    std::size_t max_mix_frames = 4096;
    std::uint64_t prefetch_us = 100000;
    std::size_t max_completions = 1024;
    bool drop_old_frames = true; // Strict budget probes can opt out.
};
struct VideoInfo {
    VideoHandle handle = 0;
    VideoState state = VideoState::completed;
    VideoMetadata metadata;
    std::uint64_t media_time_us = 0;
    std::uint64_t completed_loops = 0;
    std::int32_t gain = 1000;
};
struct VideoCompletion {
    VideoHandle handle = 0;
    VideoCompletionReason reason = VideoCompletionReason::eof;
    std::string error;
    // Natural EOF freezes the listener before owner delivery. Unregistration
    // or object replacement cannot change an already-produced event.
    std::function<void()> finish_listener;
};
struct VideoServiceStats {
    std::size_t tracks = 0, pending_frames = 0, image_bytes = 0, pcm_bytes = 0;
    std::uint64_t dropped_frames = 0;
};
// Runtime owns names, Scene publication, waits and finish delivery. Supported
// resource-backed layer decoders can prefetch on a service-owned worker.
// Decoded EOF plus the actual frame/audio end time completes a finite instance.
class VideoService {
public:
    explicit VideoService(VideoServiceLimits limits = {});
    ~VideoService();
    // Pure empty-candidate preparation. Old tracks, decoder work and pending
    // completions stay with the live owner; stale handles cannot collide after
    // normal Runtime owner publication. Serial construction-thread access only.
    void prepare_handle_adoption(const VideoService& live);
    VideoService(const VideoService&) = delete;
    VideoService& operator=(const VideoService&) = delete;
    // Decode/validate initial data before publishing a new handle; failure leaves
    // existing tracks intact. Caller replaces a named slot only after success.
    VideoHandle start(std::unique_ptr<VideoDecoder> decoder, VideoPlaybackOptions options,
                      std::uint32_t now_ms);
    void tick(std::uint32_t now_ms);
    // Display-driven layers establish their origin on the first actual display.
    // Only this consumer releases natural terminal playback and queues EOF;
    // explicit retire/reset remain cancellation without a finish event.
    void display(VideoHandle handle, std::uint32_t now_ms);
    bool skip(VideoHandle handle);
    void pause(VideoHandle handle, bool paused, std::uint32_t now_ms);
    void set_gain(VideoHandle handle, std::int32_t gain);
    void set_finish_listener(VideoHandle handle, std::function<void()> listener);
    void retire(VideoHandle handle);
    void reset();
    bool contains(VideoHandle handle) const;
    VideoInfo info(VideoHandle handle) const;
    std::shared_ptr<const RgbaImage> image(VideoHandle handle) const;
    // 48 kHz stereo S16, mixed/clipped across live tracks with their gain.
    // The output window starts at the current media clock or previous output
    // end, whichever is later. Owner tick trims obsolete queued audio. Mixing
    // never advances the visual clock; it can prefetch at most caller budget.
    // Skip/retire/reset and a true loop rewind flush old queued audio/cursors.
    std::vector<std::int16_t> mix_audio(std::size_t frames);
    // In prepared_pcm mode the consumer mixes already published data. In
    // decode_on_consumer mode it may also drive serial, non-worker decoders.
    // Worker-driven audible layers use the sample clock after first Display.
    // Silent worker-driven layers use actual display time. Initial picture
    // admission, Scene publication and finish delivery stay owner-ordered.
    VideoAudioOutput open_audio_output(VideoAudioMode mode = VideoAudioMode::prepared_pcm);
    void close_audio_output();
    bool audio_output_open() const;
    void prepare_audio_output();
    std::vector<VideoCompletion> pump_completions();
    VideoServiceStats stats() const;
private:
    friend class VideoAudioOutput;
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
class VideoAudioOutput {
public:
    VideoAudioOutput() = default;
    ~VideoAudioOutput();
    VideoAudioOutput(VideoAudioOutput&&) noexcept;
    VideoAudioOutput& operator=(VideoAudioOutput&&) noexcept;
    VideoAudioOutput(const VideoAudioOutput&) = delete;
    VideoAudioOutput& operator=(const VideoAudioOutput&) = delete;
    bool active() const;
    void close();
    std::uint64_t missing_frames() const;
    std::vector<std::int16_t> mix(std::size_t frames);
    // Stages movie PCM before consuming ordinary PCM. A failed ordinary mix
    // leaves movie cursors untouched; commit performs no allocation or callbacks.
    AudioMixResult combine(AudioOutput& ordinary, std::size_t frames);
private:
    friend class VideoService;
    struct State;
    explicit VideoAudioOutput(std::shared_ptr<State> state);
    AudioMixResult consume(AudioOutput* ordinary, std::size_t frames);
    std::shared_ptr<State> state_;
};
}
