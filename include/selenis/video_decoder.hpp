// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/images.hpp"
#include "selenis/resources.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <variant>

namespace selenis {
struct VideoDecodeLimits {
    unsigned max_dimension = 4096;
    std::size_t max_rgba_bytes = 64 * 1024 * 1024;
    std::size_t max_packet_bytes = 16 * 1024 * 1024;
    std::size_t max_probe_bytes = 2 * 1024 * 1024;
    std::size_t max_packets_per_unit = 8192;
    std::size_t max_pcm_frames_per_block = 65536;
};
struct VideoMetadata {
    unsigned width = 0, height = 0;
    bool has_audio = false;
    std::optional<std::uint64_t> duration_us;
};
struct VideoFrame {
    std::shared_ptr<const RgbaImage> image;
    std::int64_t timestamp_us = 0;
    std::uint64_t duration_us = 0;
};
// Producer facts for an audio block. These do not change its presentation or
// admission policy; the service retains them when reporting a clock failure.
// Source timestamps use the recorded stream time base, delay/normalized time
// use clock_base ticks, and output positions/counts use 48 kHz stereo frames.
struct VideoAudioDecodeTrace {
    bool resampler_tail = false;
    int stream_index = -1;
    std::optional<std::int64_t> best_effort_timestamp, frame_pts, frame_dts;
    int time_base_num = 0, time_base_den = 0;
    int input_rate = 0, input_samples = 0;
    std::optional<std::int64_t> input_clock_before, input_start_sample, input_clock_after;
    std::int64_t origin_us = 0, clock_base = 0, delay = 0, normalized_time = 0;
    std::int64_t first_output_sample = 0;
    std::optional<std::int64_t> previous_output_end;
    int output_samples = 0;
    std::int64_t frame_duration = 0;
    int frame_flags = 0;
    std::optional<std::int64_t> source_input_sample, source_duration_end_sample;
    std::int64_t input_correction_samples = 0, explicit_gap_samples = 0;
};
struct VideoAudioBlock {
    // Signed timestamps allow the owner to trim codec preroll before time zero.
    std::int64_t timestamp_us = 0;
    std::vector<std::int16_t> stereo;
    static constexpr std::uint32_t sample_rate = 48000;
    std::optional<VideoAudioDecodeTrace> decode_trace;
};
struct VideoEnd {};
using VideoDecodedUnit = std::variant<VideoFrame, VideoAudioBlock, VideoEnd>;
// Serial, owning decoder. It has no wall clock, Scene, Lua or output device.
class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;
    virtual VideoMetadata metadata() const = 0;
    virtual VideoDecodedUnit next() = 0;
    // Restores the original demux/codec/resampler start state through the owned stream.
    virtual void rewind() = 0;
};
bool video_ffmpeg_available() noexcept;
// A failed external presentation hands its original mounted stream back.
// Playback timestamps begin at the supplied media position on the new clock.
std::unique_ptr<VideoDecoder> open_fullscreen_video_fallback(std::shared_ptr<const ResourceStream> stream,
    VideoDecodeLimits limits, std::uint64_t position_us);
// Explicit optional FFmpeg backend; opaque Ogg/MOV/ASF containers and
// Theora/H264/HEVC/MPEG4/WMV3 pictures with AAC/Vorbis/Opus/PCM S16LE audio,
// plus WMAv2, WMA Pro and WMA Lossless audio in ASF. Requires matching selected decoders.
// All IO goes through the owned ResourceStream; no URL/file/device fallback.
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream,
                                               VideoDecodeLimits limits = {});
// Theora layer video can supply a second Theora stream for raw luma coverage.
// Paired frames must have matching dimensions and presentation timing.
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream,
    VideoDecodeLimits limits, std::unique_ptr<ResourceStream> alpha_stream);
enum class VideoAlphaEndPolicy { require_matching_frames, retain_last_frame };
// A one-shot layer can retain the most recent matched luma through the picture tail.
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream,
    VideoDecodeLimits limits, std::unique_ptr<ResourceStream> alpha_stream, VideoAlphaEndPolicy alpha_end);
}
