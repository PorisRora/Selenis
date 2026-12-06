// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/video_service.hpp"
#include "video_resource_decoder.hpp"
#include "video_pixel_pool.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
std::uint64_t sample_frame(std::uint64_t us) {
    return us / 1000 * 48 + (us % 1000 * 48 + 500) / 1000;
}
std::uint64_t sample_time(std::uint64_t frame) {
    const auto tail = frame % 48 * 1000 / 48;
    if (frame / 48 > (std::numeric_limits<std::uint64_t>::max() - tail) / 1000)
        throw std::length_error("video audio time overflow");
    return frame / 48 * 1000 + tail;
}
void validate_limits(const VideoServiceLimits& limits) {
    if (!limits.max_tracks || !limits.max_pending_frames || !limits.max_image_bytes
        || !limits.max_pcm_bytes || !limits.max_units_per_tick || !limits.max_mix_frames || !limits.prefetch_us
        || !limits.max_completions)
        throw std::invalid_argument("video service limits must be positive");
}
std::uint64_t add_time(std::uint64_t time, std::uint64_t amount) {
    if (amount > std::numeric_limits<std::uint64_t>::max() - time)
        throw std::length_error("video media time overflow");
    return time + amount;
}
}
namespace {
struct AudioChunk {
    std::uint64_t start_frame = 0;
    std::size_t first_frame = 0;
    std::vector<std::int16_t> stereo;
    std::size_t frames() const { return stereo.size() / 2 - first_frame; }
    std::uint64_t end_frame() const { return start_frame + frames(); }
};
struct VideoPcmTrack {
    std::deque<AudioChunk> chunks;
    std::uint64_t cursor = 0, media_frame = 0, decoded_end = 0;
    std::int32_t gain = 1000;
    bool playing = false, eof = false, has_audio = false;
};
struct VideoPcmBus {
    // Never held across decoder/provider work, Lua or presentation callbacks.
    std::recursive_mutex mutex;
    std::map<VideoHandle, std::shared_ptr<VideoPcmTrack>> tracks;
    bool alive = true, attached = false;
    std::uint64_t generation = 0, missing = 0;
    std::thread::id consumer;
    std::size_t max_frames = 4096;
};
void trim_pcm(VideoPcmTrack& pcm, std::uint64_t before) {
    while (!pcm.chunks.empty()) {
        auto& chunk = pcm.chunks.front();
        if (chunk.end_frame() <= before) { pcm.chunks.pop_front(); continue; }
        if (chunk.start_frame < before) {
            chunk.first_frame += static_cast<std::size_t>(before - chunk.start_frame);
            chunk.start_frame = before;
        }
        break;
    }
}
}
struct VideoAudioOutput::State {
    std::shared_ptr<VideoPcmBus> bus;
    std::shared_ptr<VideoService::Impl> decoder_owner;
    std::uint64_t generation;
};
struct VideoService::Impl {
    struct AudioBoundary {
        std::int64_t timestamp_us = 0;
        std::size_t raw_frames = 0, trimmed_frames = 0;
        std::uint64_t converted_start = 0, admitted_start = 0, admitted_end = 0;
        std::optional<VideoAudioDecodeTrace> decode_trace;
    };
    struct Track {
        std::shared_ptr<VideoDecoder> decoder;
        VideoInfo info;
        VideoPlaybackOptions options;
        std::uint32_t last_ms = 0;
        std::shared_ptr<const RgbaImage> current;
        std::deque<VideoFrame> frames;
        std::shared_ptr<VideoPcmTrack> audio = std::make_shared<VideoPcmTrack>();
        std::uint64_t decoded_video_end_us = 0, decoded_audio_end_frame = 0, end_us = 0;
        std::optional<std::int64_t> last_video_pts;
        bool eof = false;
        bool display_started = false;
        bool independent = false;
        bool threaded = false;
        bool has_alpha_companion = false;
        std::uint64_t position_us = 0, loop_us = 0;
        std::size_t worker_units = 0;
        std::exception_ptr worker_error;
        std::uint64_t decode_offset_us = 0, initial_loops = 0;
        std::optional<std::uint64_t> loop_extent_frames;
        std::uint64_t decode_cycle = 0;
        std::shared_ptr<const RgbaImage> prepared_image;
        std::optional<std::string> decode_error;
        std::function<void()> finish_listener;
        std::optional<AudioBoundary> previous_audio;
    };
    explicit Impl(VideoServiceLimits selected) : limits(selected), pixel_pool(std::make_shared<detail::VideoPixelPool>(selected.max_image_bytes)),
        owner(std::this_thread::get_id()) {
        validate_limits(limits);
        pcm->max_frames = limits.max_mix_frames;
    }
    void require_owner() const {
        if (std::this_thread::get_id() != owner) throw std::logic_error("video service used from another owner thread");
    }
    std::unique_lock<std::recursive_mutex> owner_lock() const {
        require_owner();
        return std::unique_lock<std::recursive_mutex>(access);
    }
    Track& track(VideoHandle handle) const {
        const auto found = tracks.find(handle);
        if (found == tracks.end()) throw std::out_of_range("video handle is not live");
        return *found->second;
    }
    void add_stats(VideoServiceStats& stats, const Track& track) const {
        ++stats.tracks;
        stats.pending_frames += track.frames.size();
        const auto count_image = [&](const std::shared_ptr<const RgbaImage>& image) {
            if (image && !pixel_pool->owns(image)) stats.image_bytes += image->pixels.capacity();
        };
        count_image(track.current);
        if (track.prepared_image && track.prepared_image != track.current)
            count_image(track.prepared_image);
        for (const auto& frame : track.frames)
            if (frame.image != track.current) count_image(frame.image);
        for (const auto& block : track.audio->chunks) stats.pcm_bytes += block.stereo.capacity() * sizeof(std::int16_t);
    }
    VideoServiceStats stats(const Track* candidate = nullptr) const {
        std::lock_guard<std::recursive_mutex> state_lock(access);
        std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
        VideoServiceStats result;
        result.dropped_frames = dropped_frames;
        for (const auto& pair : tracks)
            if (pair.second.get() != candidate) add_stats(result, *pair.second);
        if (opening && opening.get() != candidate) add_stats(result, *opening);
        if (candidate) add_stats(result, *candidate);
        result.image_bytes = pixel_pool->account_external(result.image_bytes);
        return result;
    }
    void check_budget(const Track& candidate) const {
        const auto total = stats(&candidate);
        if (candidate.frames.size() > limits.max_pending_frames || total.image_bytes > limits.max_image_bytes)
            throw std::length_error("video pending-frame/image byte limit exceeded");
        if (total.pcm_bytes > limits.max_pcm_bytes) throw std::length_error("video queued-PCM byte limit exceeded");
    }
    std::uint64_t dropped_frames = 0;
    void append_frame(Track& track, VideoFrame frame) {
        if (!frame.image || !frame.image->width || !frame.image->height || !frame.duration_us || frame.timestamp_us < 0
            || static_cast<std::uint64_t>(frame.image->width) * frame.image->height > std::numeric_limits<std::size_t>::max() / 4
            || frame.image->pixels.size() != static_cast<std::size_t>(frame.image->width) * frame.image->height * 4)
            throw std::invalid_argument("decoded video frame is invalid");
        if (frame.image->width != track.info.metadata.width || frame.image->height != track.info.metadata.height)
            throw std::invalid_argument("video dimensions changed during playback");
        if (track.last_video_pts && frame.timestamp_us < *track.last_video_pts)
            throw std::invalid_argument("decoded video timestamps moved backwards");
        const auto end = add_time(static_cast<std::uint64_t>(frame.timestamp_us), frame.duration_us);
        if (track.threaded) {
            // A producer can return a vector whose capacity exceeds the pixel
            // count in its metadata. Do not make a rejected picture visible,
            // or let it charge another track while its error awaits Display.
            stats(&track);
            const auto extra = frame.image == track.current || pixel_pool->owns(frame.image) ? 0 : frame.image->pixels.capacity();
            if (track.frames.size() >= limits.max_pending_frames || !pixel_pool->can_acquire(extra))
                throw std::length_error("video pending-frame/image byte limit exceeded");
            track.frames.push_back(std::move(frame));
            track.last_video_pts = track.frames.back().timestamp_us;
            track.decoded_video_end_us = std::max(track.decoded_video_end_us, end);
            track.end_us = std::max(track.end_us, end);
            return;
        }
        track.last_video_pts = frame.timestamp_us;
        track.decoded_video_end_us = std::max(track.decoded_video_end_us, end);
        track.end_us = std::max(track.end_us, end);
        if (limits.drop_old_frames) {
            if (track.independent) prepare_frame(track, sample_time(track.audio->cursor));
            else publish_frame(track);
        }
        track.frames.push_back(std::move(frame));
        if (limits.drop_old_frames) {
            while (track.frames.size() > 1 && (track.frames.size() > limits.max_pending_frames
                   || stats(&track).image_bytes > limits.max_image_bytes)) {
                track.frames.pop_front();
                if (dropped_frames != UINT64_MAX) ++dropped_frames;
            }
        }
        check_budget(track);
    }
    void append_audio(Track& track, VideoAudioBlock block) {
        if (block.stereo.empty() || block.stereo.size() % 2) throw std::invalid_argument("decoded video PCM block is invalid");
        AudioBoundary boundary;
        boundary.timestamp_us = block.timestamp_us;
        boundary.raw_frames = block.stereo.size() / 2;
        boundary.decode_trace = std::move(block.decode_trace);
        AudioChunk chunk; chunk.stereo = std::move(block.stereo);
        if (block.timestamp_us < 0) {
            const auto magnitude = static_cast<std::uint64_t>(-(block.timestamp_us + 1)) + 1;
            const auto skip = sample_frame(magnitude);
            if (skip >= chunk.stereo.size() / 2) return;
            chunk.first_frame = static_cast<std::size_t>(skip);
            chunk.start_frame = 0;
        } else chunk.start_frame = sample_frame(static_cast<std::uint64_t>(block.timestamp_us));
        boundary.trimmed_frames = chunk.first_frame;
        boundary.converted_start = chunk.start_frame;
        // Microsecond timestamp rounding may differ by a single output sample.
        if (chunk.start_frame && track.decoded_audio_end_frame
            && (chunk.start_frame > track.decoded_audio_end_frame ? chunk.start_frame - track.decoded_audio_end_frame
                                                                 : track.decoded_audio_end_frame - chunk.start_frame) <= 1)
            chunk.start_frame = track.decoded_audio_end_frame;
        boundary.admitted_start = chunk.start_frame;
        boundary.admitted_end = add_time(chunk.start_frame, chunk.frames());
        if (chunk.start_frame < track.decoded_audio_end_frame) {
            std::ostringstream message;
            message << "decoded video audio timestamps overlap; prior=";
            if (track.previous_audio) describe_audio(message, *track.previous_audio);
            else message << "N/A";
            message << "; current=";
            describe_audio(message, boundary);
            throw std::invalid_argument(message.str());
        }
        // Admit before making this block visible to the independent consumer.
        std::lock_guard<std::recursive_mutex> state_lock(access);
        std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
        const auto retained = stats(&track).pcm_bytes;
        const auto bytes = chunk.stereo.capacity() * sizeof(std::int16_t);
        if (retained > limits.max_pcm_bytes || bytes > limits.max_pcm_bytes - retained)
            throw std::length_error("video queued-PCM byte limit exceeded");
        track.audio->chunks.push_back(std::move(chunk));
        track.decoded_audio_end_frame = boundary.admitted_end;
        track.audio->decoded_end = track.decoded_audio_end_frame;
        track.end_us = std::max(track.end_us, sample_time(track.decoded_audio_end_frame));
        check_budget(track);
        track.previous_audio = std::move(boundary);
    }
    template<class T> static void optional_fact(std::ostream& out, const std::optional<T>& value) {
        if (value) out << *value;
        else out << "N/A";
    }
    static void describe_audio(std::ostream& out, const AudioBoundary& block) {
        out << "{timestamp_us=" << block.timestamp_us << ",raw_frames=" << block.raw_frames
            << ",trimmed_frames=" << block.trimmed_frames << ",converted_start=" << block.converted_start
            << ",admitted_start=" << block.admitted_start << ",admitted_end=" << block.admitted_end
            << ",trace=";
        if (!block.decode_trace) { out << "N/A}"; return; }
        const auto& trace = *block.decode_trace;
        out << "{tail=" << trace.resampler_tail << ",stream=" << trace.stream_index << ",best_effort=";
        optional_fact(out, trace.best_effort_timestamp);
        out << ",pts="; optional_fact(out, trace.frame_pts);
        out << ",dts="; optional_fact(out, trace.frame_dts);
        out << ",time_base=" << trace.time_base_num << '/' << trace.time_base_den
            << ",input_rate=" << trace.input_rate << ",input_samples=" << trace.input_samples
            << ",input_before="; optional_fact(out, trace.input_clock_before);
        out << ",input_start="; optional_fact(out, trace.input_start_sample);
        out << ",input_after="; optional_fact(out, trace.input_clock_after);
        out << ",origin_us=" << trace.origin_us << ",clock_base=" << trace.clock_base
            << ",delay=" << trace.delay << ",normalized_time=";
        if (trace.resampler_tail) out << "N/A";
        else out << trace.normalized_time;
        out << ",first_output_sample=" << trace.first_output_sample << ",previous_output_end=";
        optional_fact(out, trace.previous_output_end);
        out << ",output_samples=" << trace.output_samples << ",frame_duration=";
        if (trace.resampler_tail) out << "N/A";
        else out << trace.frame_duration;
        out << ",frame_flags=";
        if (trace.resampler_tail) out << "N/A";
        else out << trace.frame_flags;
        out << ",source_input_sample="; optional_fact(out, trace.source_input_sample);
        out << ",source_duration_end_sample="; optional_fact(out, trace.source_duration_end_sample);
        out << ",input_correction_samples=" << trace.input_correction_samples
            << ",explicit_gap_samples=" << trace.explicit_gap_samples << "}}";
    }
    void decode_to(Track& track, std::uint64_t horizon, std::size_t& remaining,
                   std::uint64_t required_audio_frame = 0) {
        const auto needs_data = [&] {
            if (track.eof) return track.independent && track.options.loop && track.end_us <= horizon;
            // An ended/sparse audio stream must not force unbounded future
            // video decoding. Resume when the media clock consumes this lead.
            if (limits.drop_old_frames && !track.frames.empty()
                && track.decoded_video_end_us > add_time(horizon, limits.prefetch_us)) {
                // A mux may place currently due PCM after future video packets.
                // Read toward that PCM only while another picture can be kept.
                if (!track.info.metadata.has_audio || track.decoded_audio_end_frame >= required_audio_frame
                    || track.frames.size() >= limits.max_pending_frames) return false;
                if (!room_for_picture(track)) return false;
            }
            return track.decoded_video_end_us <= horizon
                || (track.info.metadata.has_audio && track.decoded_audio_end_frame <= sample_frame(horizon));
        };
        while (needs_data()) {
            if (!remaining) throw std::length_error("video decoded-unit budget exceeded");
            --remaining;
            if (track.eof) {
                if (!track.loop_extent_frames || !*track.loop_extent_frames)
                    throw std::invalid_argument("loop video has an empty presentation extent");
                if (track.decode_cycle == UINT64_MAX || track.decode_cycle + 1 > UINT64_MAX / *track.loop_extent_frames)
                    throw std::length_error("video loop clock overflow");
                track.decoder->rewind();
                track.decode_offset_us = sample_time(++track.decode_cycle * *track.loop_extent_frames);
                track.eof = false;
            }
            auto unit = track.decoder->next();
            std::lock_guard<std::recursive_mutex> admission(access);
            accept_unit(track, std::move(unit));
        }
    }
    void accept_unit(Track& track, VideoDecodedUnit unit) {
        const auto offset = (track.independent || track.threaded) ? track.decode_offset_us : 0;
        const auto shifted = [&](std::int64_t timestamp) {
            if (offset > INT64_MAX || timestamp > INT64_MAX - static_cast<std::int64_t>(offset))
                throw std::length_error("video loop timestamp overflow");
            return timestamp + static_cast<std::int64_t>(offset);
        };
        if (auto* frame = std::get_if<VideoFrame>(&unit)) {
            frame->timestamp_us = shifted(frame->timestamp_us);
            append_frame(track, std::move(*frame));
        } else if (auto* audio = std::get_if<VideoAudioBlock>(&unit)) {
            // Preroll belongs before this cycle's origin, not to the tail of
            // its previous cycle. Trim it before shifting the timestamp.
            if (offset && audio->timestamp_us < 0) {
                const auto magnitude = static_cast<std::uint64_t>(-(audio->timestamp_us + 1)) + 1;
                const auto skipped = sample_frame(magnitude);
                if (skipped >= audio->stereo.size()/2) return;
                audio->stereo.erase(audio->stereo.begin(), audio->stereo.begin()+static_cast<std::ptrdiff_t>(skipped*2));
                audio->timestamp_us = 0;
            }
            audio->timestamp_us = shifted(audio->timestamp_us);
            append_audio(track, std::move(*audio));
        } else {
            track.eof = true;
            if (!track.last_video_pts) throw std::invalid_argument("video reached EOF without a decoded frame");
            if (track.threaded && track.options.loop) {
                const auto extent = track.end_us - track.decode_offset_us;
                if (!extent || (track.loop_us && track.loop_us != extent))
                    throw std::invalid_argument("loop video presentation extent changed after rewind");
                track.loop_us = extent;
            } else if (track.independent && track.options.loop) {
                const auto extent = sample_frame(track.end_us) - sample_frame(track.decode_offset_us);
                if (!extent || (track.loop_extent_frames && *track.loop_extent_frames != extent))
                    throw std::invalid_argument("loop video presentation extent changed after rewind");
                track.loop_extent_frames = extent;
            }
        }
    }
    // Decode may run ahead while the owner is busy. Retain only the latest
    // already-due image plus bounded future frames; Scene publication is separate.
    static void prepare_frame(Track& track, std::uint64_t position) {
        while (!track.frames.empty() && static_cast<std::uint64_t>(track.frames.front().timestamp_us) <= position) {
            track.prepared_image = std::move(track.frames.front().image);
            track.frames.pop_front();
        }
    }
    static void publish_frame(Track& track) {
        if (track.independent) {
            prepare_frame(track, sample_time(track.audio->cursor));
            if (track.prepared_image) track.current = std::move(track.prepared_image);
            return;
        }
        while (!track.frames.empty() && static_cast<std::uint64_t>(track.frames.front().timestamp_us) <= track.info.media_time_us) {
            track.current = std::move(track.frames.front().image);
            track.frames.pop_front();
        }
    }
    void publish_audio(Track& track) {
        std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
        auto& audio = *track.audio;
        if (!track.independent) audio.media_frame = sample_frame(track.threaded ? track.position_us : track.info.media_time_us);
        audio.has_audio = track.info.metadata.has_audio;
        audio.gain = track.info.gain;
        audio.eof = track.eof && !((track.independent || track.threaded) && track.options.loop);
        if (track.independent && track.eof)
            audio.decoded_end = std::max(audio.decoded_end, sample_frame(track.end_us));
        // Some Ogg muxes put several video pages before the first PCM page.
        // While it is being decoded, the mixer can play other tracks without
        // spending this movie's first samples. A full queue must still drain.
        const bool primed = !track.threaded || !audio.has_audio || track.decoded_audio_end_frame
            || track.eof || !room_for_picture(track);
        audio.playing = primed && track.info.state == VideoState::playing && (track.info.metadata.has_audio || track.independent)
            && (track.options.clock_source != VideoClockSource::display || track.display_started);
        trim_pcm(audio, std::max(audio.cursor, audio.media_frame));
    }
    void clear_audio(Track& track) {
        std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
        track.audio->chunks.clear(); track.audio->cursor = 0;
        track.audio->playing = false; track.audio->decoded_end = 0;
    }
    void prepare_audio(Track& track, std::size_t& remaining) {
        publish_audio(track);
        if (track.threaded) { work_ready.notify_one(); return; }
        std::uint64_t horizon;
        {
            std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
            if (!track.audio->playing) return;
            horizon = sample_time(std::max(track.audio->cursor, track.audio->media_frame));
        }
        horizon = add_time(horizon, limits.prefetch_us);
        decode_to(track, horizon, remaining, sample_frame(horizon));
        publish_audio(track);
    }
    void complete(Track& track, VideoCompletionReason reason, std::string error = {}) {
        if (track.info.state == VideoState::completed || track.info.state == VideoState::failed) return;
        if (completions.size() >= limits.max_completions)
            throw std::length_error("video pending-completion budget exceeded");
        // Prepare the owning event before publishing terminal state. Decoder
        // and PCM release still precede delivery by the normal owner pump.
        completions.push_back({track.info.handle, reason, std::move(error),
            reason == VideoCompletionReason::eof ? track.finish_listener : std::function<void()>{}});
        track.info.state = reason == VideoCompletionReason::failed ? VideoState::failed : VideoState::completed;
        clear_audio(track);
        track.decoder.reset(); track.frames.clear(); track.prepared_image.reset();
    }
    void advance(Track& track, std::uint32_t now_ms, std::size_t& remaining) {
        const auto delta = static_cast<std::uint32_t>(now_ms - track.last_ms);
        if (delta > INT32_MAX) throw std::invalid_argument("video clock moved backwards or exceeded its tick interval");
        track.last_ms = now_ms;
        if (track.info.state != VideoState::playing) return;
        if (track.threaded) {
            if (track.worker_error) std::rethrow_exception(track.worker_error);
            const auto position = track.independent ? sample_time(track.audio->cursor)
                : add_time(track.position_us, static_cast<std::uint64_t>(delta) * 1000);
            if (position != track.position_us) track.worker_units = 0;
            track.position_us = position;
            track.info.media_time_us = track.loop_us ? position % track.loop_us : position;
            if (track.loop_us) track.info.completed_loops = position / track.loop_us;
            prepare_frame(track, position);
            if (track.prepared_image) track.current = std::move(track.prepared_image);
            if (track.eof && !track.options.loop && position >= track.end_us)
                complete(track, VideoCompletionReason::eof);
            else publish_audio(track);
            work_ready.notify_one();
            return;
        }
        if (track.independent) {
            if (track.decode_error) { complete(track, VideoCompletionReason::failed, *track.decode_error); return; }
            const auto position = sample_time(track.audio->cursor);
            track.info.media_time_us = position;
            if (track.loop_extent_frames) {
                track.info.completed_loops = add_time(track.initial_loops, track.audio->cursor / *track.loop_extent_frames);
                track.info.media_time_us = sample_time(track.audio->cursor % *track.loop_extent_frames);
            }
            publish_frame(track);
            if (track.eof && !track.options.loop && track.audio->cursor >= sample_frame(track.end_us))
                complete(track, VideoCompletionReason::eof);
            else publish_audio(track);
            return;
        }
        track.info.media_time_us = add_time(track.info.media_time_us, static_cast<std::uint64_t>(delta) * 1000);
        publish_frame(track);
        publish_audio(track);
        decode_to(track, add_time(track.info.media_time_us, limits.prefetch_us), remaining);
        publish_frame(track);
        if (track.eof && track.info.media_time_us >= track.end_us) {
            if (!track.options.loop) { complete(track, VideoCompletionReason::eof); return; }
            if (!track.end_us) throw std::invalid_argument("loop video has an empty presentation extent");
            const auto cycles = track.info.media_time_us / track.end_us;
            clear_audio(track);
            track.decoder->rewind();
            track.info.completed_loops = add_time(track.info.completed_loops, cycles);
            track.info.media_time_us %= track.end_us;
            track.frames.clear(); track.last_video_pts.reset();
            track.previous_audio.reset();
            track.decoded_video_end_us = track.decoded_audio_end_frame = track.end_us = 0;
            {
                std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
                track.audio->cursor = sample_frame(track.info.media_time_us);
            }
            track.eof = false;
            decode_to(track, add_time(track.info.media_time_us, limits.prefetch_us), remaining);
            publish_frame(track);
        }
        publish_audio(track);
    }
    void make_independent(Track& track) {
        if (track.threaded && !track.info.metadata.has_audio) return;
        if (track.independent) return;
        track.independent = true;
        track.initial_loops = track.info.completed_loops;
        track.audio->cursor = std::max(track.audio->cursor, sample_frame(track.threaded ? track.position_us : track.info.media_time_us));
        if (track.eof && track.options.loop) track.loop_extent_frames = sample_frame(track.end_us);
        publish_audio(track);
    }
    void prepare_consumer(std::size_t frames) {
        if (!frames) return;
        auto remaining = limits.max_units_per_tick;
        for (auto& item : tracks) {
            auto& track = *item.second;
            if (!track.independent || !track.audio->playing) continue;
            if (track.threaded) {
                // Keep only the latest due picture when the display owner is
                // delayed. This clock belongs exclusively to audible tracks.
                prepare_frame(track, sample_time(track.audio->cursor));
                track.worker_units = 0;
                continue;
            }
            if (track.decode_error) throw std::runtime_error(*track.decode_error);
            try {
                const auto start = std::max(track.audio->cursor, track.audio->media_frame);
                prepare_frame(track, sample_time(start));
                trim_pcm(*track.audio, start);
                const auto end = add_time(start, frames);
                decode_to(track, add_time(sample_time(end), limits.prefetch_us), remaining, end);
                publish_audio(track);
            } catch (const std::exception& error) {
                track.decode_error = std::string(error.what()).substr(0,4096);
                throw;
            }
        }
    }
    bool room_for_picture(const Track& track) const {
        if (track.frames.size() >= limits.max_pending_frames) return false;
        stats(&track);
        const auto pixels = std::uint64_t(track.info.metadata.width) * track.info.metadata.height;
        const std::size_t channels = track.has_alpha_companion ? 5 : 4;
        return pixels <= SIZE_MAX / channels && pixel_pool->can_acquire(static_cast<std::size_t>(pixels) * channels);
    }
    bool needs_worker(const Track& track) const {
        if (!track.threaded || !track.decoder || track.worker_error || track.info.state != VideoState::playing)
            return false;
        auto position = track.position_us;
        if (track.info.metadata.has_audio) {
            std::lock_guard<std::recursive_mutex> lock(pcm->mutex);
            position = std::max(position, sample_time(track.audio->cursor));
        }
        const auto horizon = position + std::min(limits.prefetch_us, UINT64_MAX - position);
        const bool audio_due = track.info.metadata.has_audio && track.decoded_audio_end_frame < sample_frame(horizon);
        const auto queue_limit = audio_due ? limits.max_pending_frames : std::min<std::size_t>(4, limits.max_pending_frames);
        if (track.frames.size() >= queue_limit) return false;
        if (!track.frames.empty() && !room_for_picture(track)) return false;
        if (track.eof) return track.options.loop && track.end_us <= horizon;
        return track.decoded_video_end_us <= horizon || audio_due;
    }
    std::shared_ptr<Track> next_worker_track() const {
        if (opening && opening->threaded && !opening->last_video_pts && !opening->worker_error) return opening;
        const auto runnable = [this](Track& track) {
            try { return needs_worker(track); }
            catch (...) { track.worker_error = std::current_exception(); return false; }
        };
        const auto begin = tracks.upper_bound(last_worker_handle);
        for (auto it = begin; it != tracks.end(); ++it)
            if (runnable(*it->second)) return it->second;
        for (auto it = tracks.begin(); it != begin; ++it)
            if (runnable(*it->second)) return it->second;
        return {};
    }
    void run_worker() {
        std::unique_lock<std::recursive_mutex> lock(access);
        for (;;) {
            std::shared_ptr<Track> target;
            work_ready.wait(lock, [&] { return shutdown || bool(target = next_worker_track()); });
            if (shutdown) return;
            last_worker_handle = target->info.handle;
            const bool rewind = target->eof;
            auto decoder = target->decoder;
            std::exception_ptr error;
            VideoDecodedUnit unit;
            const bool within_budget = target->worker_units < limits.max_units_per_tick;
            if (within_budget) ++target->worker_units;
            lock.unlock();
            try {
                if (!within_budget) throw std::length_error("video decoded-unit budget exceeded");
                if (rewind) decoder->rewind();
                unit = decoder->next();
            } catch (...) { error = std::current_exception(); }
            lock.lock();
            const auto live = tracks.find(target->info.handle);
            if (!shutdown && target->decoder && (opening == target || (live != tracks.end() && live->second == target))) {
                if (!error) {
                    try {
                        if (rewind) {
                            target->decode_offset_us = target->end_us;
                            target->eof = false;
                        }
                        accept_unit(*target, std::move(unit));
                        publish_audio(*target);
                    } catch (...) { error = std::current_exception(); }
                }
                target->worker_error = std::move(error);
                if (opening == target) first_ready.notify_one();
            }
            // A retired instance may still be held by this in-flight read. Its
            // source, codec and queued pictures can be released outside access.
            lock.unlock();
            unit = VideoEnd{};
            decoder.reset();
            target.reset();
            lock.lock();
        }
    }
    void prepare_first(const std::shared_ptr<Track>& track, std::unique_lock<std::recursive_mutex>& lock) {
        if (!worker.joinable()) worker = std::thread([this] { run_worker(); });
        work_ready.notify_one();
        first_ready.wait(lock, [&] { return track->last_video_pts || track->worker_error; });
        if (track->worker_error) std::rethrow_exception(track->worker_error);
    }
    mutable std::recursive_mutex access;
    std::condition_variable_any work_ready, first_ready;
    std::thread worker;
    std::shared_ptr<Track> opening;
    VideoHandle last_worker_handle = 0;
    bool shutdown = false;
    bool consumer_decoding = false;
    std::shared_ptr<VideoPcmBus> pcm = std::make_shared<VideoPcmBus>();
    VideoServiceLimits limits;
    std::shared_ptr<detail::VideoPixelPool> pixel_pool;
    std::thread::id owner;
    std::map<VideoHandle, std::shared_ptr<Track>> tracks;
    std::vector<VideoCompletion> completions;
    VideoHandle next_handle = 1;
};
VideoService::VideoService(VideoServiceLimits limits) : impl_(std::make_shared<Impl>(limits)) {}
VideoService::~VideoService() {
    {
        std::lock_guard<std::recursive_mutex> state_lock(impl_->access);
        std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
        impl_->shutdown = true;
        impl_->pcm->alive = false; impl_->pcm->attached = false;
        impl_->pcm->tracks.clear(); impl_->tracks.clear(); impl_->completions.clear();
    }
    impl_->work_ready.notify_one();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->pixel_pool->close();
}
void VideoService::prepare_handle_adoption(const VideoService& live) {
    const auto owner_access = impl_->owner_lock();
    const auto live_access = live.impl_->owner_lock();
    if (!impl_->tracks.empty() || !impl_->completions.empty())
        throw std::logic_error("video handle adoption requires an empty isolated candidate");
    impl_->next_handle = std::max(impl_->next_handle, live.impl_->next_handle);
}
VideoHandle VideoService::start(std::unique_ptr<VideoDecoder> decoder, VideoPlaybackOptions options, std::uint32_t now_ms) {
    auto owner_access = impl_->owner_lock();
    if (!decoder) throw std::invalid_argument("video decoder is null");
    if (options.clock_source != VideoClockSource::owner_frame && options.clock_source != VideoClockSource::display)
        throw std::invalid_argument("video clock source is unsupported");
    if (impl_->tracks.size() >= impl_->limits.max_tracks) throw std::length_error("video track-count limit exceeded");
    if (impl_->next_handle == std::numeric_limits<VideoHandle>::max()) throw std::length_error("video handle sequence exhausted");
    owner_access.unlock();
    auto candidate = std::make_shared<Impl::Track>();
    auto* resource_decoder = dynamic_cast<detail::ResourceVideoDecoder*>(decoder.get());
    candidate->threaded = options.clock_source == VideoClockSource::display && resource_decoder && resource_decoder->threaded_layer();
    if (candidate->threaded) {
        candidate->has_alpha_companion = resource_decoder->has_alpha_companion();
        resource_decoder->use_pixel_pool(impl_->pixel_pool);
    }
    candidate->info.metadata = decoder->metadata();
    if (!candidate->info.metadata.width || !candidate->info.metadata.height)
        throw std::invalid_argument("video metadata dimensions are invalid");
    candidate->info.state = VideoState::playing;
    candidate->decoder = std::move(decoder); candidate->options = options;
    candidate->info.gain = options.gain; candidate->last_ms = now_ms;
    candidate->info.handle = impl_->next_handle;
    const auto handle = candidate->info.handle;
    owner_access.lock();
    impl_->opening = candidate;
    try {
        impl_->stats();
        if (candidate->threaded) {
            impl_->prepare_first(candidate, owner_access);
        } else {
            owner_access.unlock();
            auto remaining = impl_->limits.max_units_per_tick;
            impl_->decode_to(*candidate, impl_->limits.prefetch_us, remaining);
            owner_access.lock();
        }
        impl_->publish_frame(*candidate);
        impl_->check_budget(*candidate);
        if (impl_->consumer_decoding) impl_->make_independent(*candidate);
        impl_->publish_audio(*candidate);
        std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
        impl_->pcm->tracks.emplace(handle, candidate->audio);
        try { impl_->tracks.emplace(handle, candidate); }
        catch (...) { impl_->pcm->tracks.erase(handle); throw; }
    } catch (...) {
        if (!owner_access.owns_lock()) owner_access.lock();
        impl_->opening.reset();
        impl_->stats();
        throw;
    }
    impl_->opening.reset();
    ++impl_->next_handle;
    impl_->work_ready.notify_one();
    return handle;
}
void VideoService::tick(std::uint32_t now_ms) {
    const auto owner_access = impl_->owner_lock();
    auto remaining = impl_->limits.max_units_per_tick;
    for (auto& pair : impl_->tracks) {
        auto& track = *pair.second;
        // Layer Display owns its first clock sample and later requests. A
        // global frame cannot start, finish or release a hidden layer instance.
        if (track.options.clock_source == VideoClockSource::display) continue;
        try { impl_->advance(track, now_ms, remaining); }
        catch (const std::exception& error) { impl_->complete(track, VideoCompletionReason::failed, std::string(error.what()).substr(0, 4096)); }
    }
}
void VideoService::display(VideoHandle handle, std::uint32_t now_ms) {
    const auto owner_access = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    auto& track = *found->second;
    if (track.options.clock_source != VideoClockSource::display
        || (track.info.state != VideoState::playing && track.info.state != VideoState::paused)) return;
    if (!track.display_started) {
        // Initial decode can already have observed EOF. That is not authority
        // to advance presentation or emit a finish before the real Display.
        track.last_ms = now_ms;
        track.display_started = true;
    }
    auto remaining = impl_->limits.max_units_per_tick;
    try { impl_->advance(track, now_ms, remaining); }
    catch (const std::exception& error) {
        impl_->complete(track, VideoCompletionReason::failed, std::string(error.what()).substr(0, 4096));
    }
}
bool VideoService::skip(VideoHandle handle) {
    const auto owner_access = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return false;
    auto& track = *found->second;
    if (!track.options.allow_skip || (track.info.state != VideoState::playing && track.info.state != VideoState::paused)) return false;
    impl_->complete(track, VideoCompletionReason::skipped);
    return true;
}
void VideoService::pause(VideoHandle handle, bool paused, std::uint32_t now_ms) {
    const auto owner_access = impl_->owner_lock();
    const auto target = impl_->tracks.find(handle);
    if (target != impl_->tracks.end() && target->second->options.clock_source == VideoClockSource::display && !target->second->threaded)
        throw std::logic_error("pause for display-driven video is unsupported");
    tick(now_ms);
    const auto found = impl_->tracks.find(handle);
    if (found == impl_->tracks.end()) return;
    auto& track = *found->second;
    if (track.threaded && track.display_started) display(handle, now_ms);
    if (track.info.state == VideoState::playing || track.info.state == VideoState::paused)
        track.info.state = paused ? VideoState::paused : VideoState::playing;
    impl_->publish_audio(track);
    impl_->work_ready.notify_one();
}
void VideoService::set_gain(VideoHandle handle, std::int32_t gain) {
    const auto owner_access = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    if (found != impl_->tracks.end()) {
        found->second->info.gain = gain;
        impl_->publish_audio(*found->second);
    }
}
void VideoService::set_finish_listener(VideoHandle handle, std::function<void()> listener) {
    const auto owner_access = impl_->owner_lock();
    impl_->track(handle).finish_listener = std::move(listener);
}
void VideoService::retire(VideoHandle handle) {
    const auto owner_access = impl_->owner_lock();
    // Preserve an already-produced natural event independently of its object;
    // cancellation still drops unconsumed non-listener service results.
    auto& pending = impl_->completions;
    pending.erase(std::remove_if(pending.begin(), pending.end(), [handle](const VideoCompletion& completion) {
        return completion.handle == handle
            && !(completion.reason == VideoCompletionReason::eof && completion.finish_listener);
    }), pending.end());
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
        impl_->pcm->tracks.erase(handle);
    }
    impl_->tracks.erase(handle);
    impl_->stats();
    impl_->work_ready.notify_one();
}
void VideoService::reset() {
    const auto owner_access = impl_->owner_lock();
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
        impl_->pcm->tracks.clear();
    }
    impl_->tracks.clear(); impl_->completions.clear();
    impl_->stats();
    impl_->work_ready.notify_one();
}
bool VideoService::contains(VideoHandle handle) const { const auto owner_access = impl_->owner_lock(); return impl_->tracks.count(handle) != 0; }
VideoInfo VideoService::info(VideoHandle handle) const { const auto owner_access = impl_->owner_lock(); return impl_->track(handle).info; }
std::shared_ptr<const RgbaImage> VideoService::image(VideoHandle handle) const {
    const auto owner_access = impl_->owner_lock();
    const auto found = impl_->tracks.find(handle);
    return found == impl_->tracks.end() ? nullptr : found->second->current;
}
std::vector<std::int16_t> VideoService::mix_audio(std::size_t frames) {
    const auto owner_access = impl_->owner_lock();
    if (frames > impl_->limits.max_mix_frames || frames > std::numeric_limits<std::size_t>::max() / 2)
        throw std::length_error("video mix frame limit exceeded");
    if (audio_output_open()) throw std::logic_error("video audio output is attached");
    if (impl_->consumer_decoding) impl_->prepare_consumer(frames);
    std::vector<std::int64_t> sums(frames * 2, 0);
    auto remaining = impl_->limits.max_units_per_tick;
    for (auto& pair : impl_->tracks) {
        auto& track = *pair.second;
        if (track.info.state != VideoState::playing || !track.info.metadata.has_audio || !frames) continue;
        if (track.options.clock_source == VideoClockSource::display && !track.display_started) continue;
        try {
            const auto start = std::max(track.audio->cursor, sample_frame(track.info.media_time_us));
            const auto end = add_time(start, frames);
            if (!track.threaded) impl_->decode_to(track, sample_time(end), remaining, end);
            const auto gain = std::clamp<std::int32_t>(track.info.gain, 0, 1000);
            for (const auto& chunk : track.audio->chunks) {
                const auto first = std::max(start, chunk.start_frame), last = std::min(end, chunk.end_frame());
                for (auto index = first; index < last; ++index) {
                    const auto source = static_cast<std::size_t>(index - chunk.start_frame) + chunk.first_frame;
                    const auto target = static_cast<std::size_t>(index - start);
                    sums[target * 2] += static_cast<std::int64_t>(chunk.stereo[source * 2]) * gain / 1000;
                    sums[target * 2 + 1] += static_cast<std::int64_t>(chunk.stereo[source * 2 + 1]) * gain / 1000;
                }
            }
            track.audio->cursor = end;
            trim_pcm(*track.audio, end);
            if (track.threaded) impl_->work_ready.notify_one();
        } catch (const std::exception& error) {
            impl_->complete(track, VideoCompletionReason::failed, std::string(error.what()).substr(0, 4096));
        }
    }
    std::vector<std::int16_t> result(sums.size());
    std::transform(sums.begin(), sums.end(), result.begin(), [](std::int64_t sample) {
        return static_cast<std::int16_t>(std::clamp<std::int64_t>(sample, INT16_MIN, INT16_MAX));
    });
    return result;
}
VideoAudioOutput VideoService::open_audio_output(VideoAudioMode mode) {
    const auto owner_access = impl_->owner_lock();
    if (mode != VideoAudioMode::prepared_pcm && mode != VideoAudioMode::decode_on_consumer)
        throw std::invalid_argument("video audio mode is unsupported");
    if (impl_->consumer_decoding && mode != VideoAudioMode::decode_on_consumer)
        throw std::logic_error("sample-clock video cannot return to owner-clock decoding");
    auto state = std::make_shared<VideoAudioOutput::State>();
    std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
    if (impl_->pcm->attached) throw std::logic_error("video audio output already attached");
    if (impl_->pcm->generation == UINT64_MAX) throw std::length_error("video audio generation exhausted");
    if (mode == VideoAudioMode::decode_on_consumer) {
        impl_->consumer_decoding = true;
        for (auto& item : impl_->tracks) impl_->make_independent(*item.second);
        state->decoder_owner = impl_;
    }
    state->bus = impl_->pcm; state->generation = ++impl_->pcm->generation;
    impl_->pcm->consumer = {}; impl_->pcm->missing = 0; impl_->pcm->attached = true;
    return VideoAudioOutput(std::move(state));
}
void VideoService::close_audio_output() {
    const auto owner_access = impl_->owner_lock();
    std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
    impl_->pcm->attached = false;
}
bool VideoService::audio_output_open() const {
    const auto owner_access = impl_->owner_lock();
    std::lock_guard<std::recursive_mutex> lock(impl_->pcm->mutex);
    return impl_->pcm->attached;
}
void VideoService::prepare_audio_output() {
    const auto owner_access = impl_->owner_lock();
    if (!audio_output_open() || impl_->consumer_decoding) return;
    auto remaining = impl_->limits.max_units_per_tick;
    for (auto& pair : impl_->tracks) {
        try { impl_->prepare_audio(*pair.second, remaining); }
        catch (const std::exception& error) {
            impl_->complete(*pair.second, VideoCompletionReason::failed, std::string(error.what()).substr(0, 4096));
        }
    }
}
VideoAudioOutput::VideoAudioOutput(std::shared_ptr<State> state) : state_(std::move(state)) {}
VideoAudioOutput::~VideoAudioOutput() { close(); }
VideoAudioOutput::VideoAudioOutput(VideoAudioOutput&&) noexcept = default;
VideoAudioOutput& VideoAudioOutput::operator=(VideoAudioOutput&& other) noexcept {
    if (this != &other) { close(); state_ = std::move(other.state_); }
    return *this;
}
bool VideoAudioOutput::active() const {
    if (!state_) return false;
    std::lock_guard<std::recursive_mutex> lock(state_->bus->mutex);
    return state_->bus->alive && state_->bus->attached && state_->generation == state_->bus->generation;
}
void VideoAudioOutput::close() {
    if (!state_) return;
    std::lock_guard<std::recursive_mutex> lock(state_->bus->mutex);
    if (state_->generation == state_->bus->generation) state_->bus->attached = false;
}
std::uint64_t VideoAudioOutput::missing_frames() const {
    if (!state_) return 0;
    std::lock_guard<std::recursive_mutex> lock(state_->bus->mutex);
    return state_->generation == state_->bus->generation ? state_->bus->missing : 0;
}
AudioMixResult VideoAudioOutput::consume(AudioOutput* ordinary, std::size_t frames) {
    if (!state_) throw std::logic_error("video output is closed");
    auto& bus = *state_->bus;
    std::unique_lock<std::recursive_mutex> decoder_lock;
    if (state_->decoder_owner) decoder_lock = std::unique_lock<std::recursive_mutex>(state_->decoder_owner->access);
    std::unique_lock<std::recursive_mutex> lock(bus.mutex);
    if (!active()) throw std::logic_error("video output is retired");
    if (bus.consumer != std::thread::id{} && bus.consumer != std::this_thread::get_id())
        throw std::logic_error("video output used by another consumer");
    if (frames > bus.max_frames || frames > SIZE_MAX / 2) throw std::length_error("video mix frame limit exceeded");
    if (state_->decoder_owner) {
        lock.unlock();
        state_->decoder_owner->prepare_consumer(frames);
        lock.lock();
        if (!active()) throw std::logic_error("video output retired during decode");
    }
    std::vector<std::int64_t> sums(frames * 2);
    std::vector<std::pair<VideoPcmTrack*, std::uint64_t>> cursors;
    cursors.reserve(bus.tracks.size());
    std::uint64_t missing = 0;
    for (auto& pair : bus.tracks) {
        auto& track = *pair.second;
        if (!track.playing || !frames) continue;
        const auto start = std::max(track.cursor, track.media_frame), end = add_time(start, frames);
        const auto gain = std::clamp<std::int32_t>(track.gain, 0, 1000);
        for (const auto& chunk : track.chunks) {
            const auto first = std::max(start, chunk.start_frame), last = std::min(end, chunk.end_frame());
            for (auto i = first; i < last; ++i) {
                const auto source = static_cast<std::size_t>(i - chunk.start_frame) + chunk.first_frame;
                const auto target = static_cast<std::size_t>(i - start);
                sums[target*2] += std::int64_t(chunk.stereo[source*2]) * gain / 1000;
                sums[target*2+1] += std::int64_t(chunk.stereo[source*2+1]) * gain / 1000;
            }
        }
        // Explicit source timestamp gaps and decoded EOF silence are not starvation.
        if (track.has_audio && !track.eof && end > track.decoded_end) missing += end - std::max(start, track.decoded_end);
        cursors.emplace_back(&track, end);
    }
    AudioMixResult result;
    if (ordinary) result = ordinary->mix(frames);
    else result.stereo.resize(frames * 2);
    // Nothing below this point allocates or invokes external code.
    for (std::size_t i = 0; i < sums.size(); ++i) {
        const auto movie = std::clamp<std::int64_t>(sums[i], INT16_MIN, INT16_MAX);
        result.stereo[i] = static_cast<std::int16_t>(std::clamp<std::int64_t>(result.stereo[i]+movie, INT16_MIN, INT16_MAX));
    }
    for (const auto& cursor : cursors) {
        cursor.first->cursor = cursor.second;
        trim_pcm(*cursor.first, cursor.second);
    }
    bus.missing += missing;
    if (frames) bus.consumer = std::this_thread::get_id();
    if (state_->decoder_owner) state_->decoder_owner->work_ready.notify_one();
    return result;
}
std::vector<std::int16_t> VideoAudioOutput::mix(std::size_t frames) { return consume(nullptr, frames).stereo; }
AudioMixResult VideoAudioOutput::combine(AudioOutput& ordinary, std::size_t frames) { return consume(&ordinary, frames); }
std::vector<VideoCompletion> VideoService::pump_completions() {
    const auto owner_access = impl_->owner_lock();
    std::vector<VideoCompletion> result;
    result.swap(impl_->completions);
    // Preserve the established handle order within a collected batch.
    std::sort(result.begin(), result.end(), [](const VideoCompletion& a, const VideoCompletion& b) {
        return a.handle < b.handle;
    });
    return result;
}
VideoServiceStats VideoService::stats() const { const auto owner_access = impl_->owner_lock(); return impl_->stats(); }
}
