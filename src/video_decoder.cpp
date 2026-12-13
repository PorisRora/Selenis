// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/video_decoder.hpp"
#include "video_audio_clock.hpp"
#include "video_resource_decoder.hpp"
#include "video_pixel_pool.hpp"
#include <algorithm>
#include <climits>
#include <limits>
#include <stdexcept>
#include <utility>

#ifdef SELENIS_VIDEO_FFMPEG
#include "video_theora_color.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#include <cerrno>
#include <cstdio>
#include <exception>
#include <numeric>
#include <string>
#include <string_view>
#endif

namespace selenis {
namespace {
void validate_video_limits(const VideoDecodeLimits& limits) {
    if (!limits.max_dimension || !limits.max_rgba_bytes || !limits.max_packet_bytes
        || !limits.max_probe_bytes || !limits.max_packets_per_unit || !limits.max_pcm_frames_per_block)
        throw std::invalid_argument("video decode limits must be positive");
}
#ifdef SELENIS_VIDEO_FFMPEG
class FfmpegError final : public std::runtime_error {
public:
    FfmpegError(int status, const char* operation, const char* message, bool container_open)
        : std::runtime_error(std::string(operation) + ": " + message), status(status),
          container_open(container_open) {}
    const int status;
    const bool container_open;
};
struct UnsupportedCodec final : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

void require_ffmpeg(int result, const char* operation, bool container_open = false) {
    if (result >= 0) return;
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(result, message, sizeof(message));
    throw FfmpegError(result, operation, message, container_open);
}
bool rejects_media_input(int status) noexcept {
    return status == AVERROR_INVALIDDATA || status == AVERROR_EOF || status == AVERROR_STREAM_NOT_FOUND
        || status == AVERROR_DEMUXER_NOT_FOUND || status == AVERROR_DECODER_NOT_FOUND;
}
struct FormatDelete { void operator()(AVFormatContext* value) const { avformat_close_input(&value); } };
struct IoDelete {
    void operator()(AVIOContext* value) const {
        if (value) av_freep(&value->buffer);
        avio_context_free(&value);
    }
};
struct CodecDelete { void operator()(AVCodecContext* value) const { avcodec_free_context(&value); } };
struct FrameDelete { void operator()(AVFrame* value) const { av_frame_free(&value); } };
struct PacketDelete { void operator()(AVPacket* value) const { av_packet_free(&value); } };
struct SwsDelete { void operator()(SwsContext* value) const { sws_freeContext(value); } };
struct SwrDelete { void operator()(SwrContext* value) const { swr_free(&value); } };
struct Dictionary {
    ~Dictionary() { av_dict_free(&value); }
    AVDictionary* value = nullptr;
};
struct ChannelLayout {
    ~ChannelLayout() { av_channel_layout_uninit(&value); }
    AVChannelLayout value{};
};
using Codec = std::unique_ptr<AVCodecContext, CodecDelete>;
bool supported_video(AVCodecID codec) {
    return codec == AV_CODEC_ID_THEORA || codec == AV_CODEC_ID_H264
        || codec == AV_CODEC_ID_HEVC || codec == AV_CODEC_ID_MPEG4 || codec == AV_CODEC_ID_WMV3;
}
bool supported_audio(AVCodecID codec, std::string_view format) {
    return codec == AV_CODEC_ID_AAC || codec == AV_CODEC_ID_VORBIS
        || codec == AV_CODEC_ID_OPUS || codec == AV_CODEC_ID_PCM_S16LE
        || (format == "asf" && (codec == AV_CODEC_ID_WMAV2 || codec == AV_CODEC_ID_WMAPRO || codec == AV_CODEC_ID_WMALOSSLESS));
}
std::int64_t rescale_video_time(std::int64_t value, AVRational from, const char* failure) {
    if (from.num <= 0 || from.den <= 0)
        throw std::invalid_argument("video time base requires positive numerator and denominator");
    const auto scaled = av_rescale_q(value, from, AV_TIME_BASE_Q);
    // The configured libavutil reports an unrepresentable result as INT64_MIN.
    // Reject it before preroll/duration normalization can turn it into 0/1.
    if (scaled == INT64_MIN) throw std::length_error(failure);
    return scaled;
}
std::int64_t audio_time_difference(std::int64_t value, std::int64_t offset) {
    if ((offset > 0 && value < INT64_MIN + offset)
        || (offset < 0 && value > INT64_MAX + offset))
        throw std::length_error("video audio timestamp difference overflow");
    return value - offset;
}
std::int64_t audio_time_scale(std::int64_t value, std::int64_t multiplier) {
    if (multiplier <= 0 || value > INT64_MAX / multiplier || value < INT64_MIN / multiplier)
        throw std::length_error("video audio timestamp scale overflow");
    return value * multiplier;
}
std::int64_t rescale_audio_time(std::int64_t value, std::int64_t multiplier, std::int64_t divisor) {
    const auto scaled = av_rescale(value, multiplier, divisor);
    // libavutil reports an unrepresentable rescale with INT64_MIN. It is not a
    // usable clock value here, and must not become negative codec preroll.
    if (scaled == INT64_MIN) throw std::length_error("video audio timestamp rescale overflow");
    return scaled;
}
std::int64_t pcm_timestamp_us(std::int64_t output_sample) {
    return rescale_audio_time(output_sample, AV_TIME_BASE, VideoAudioBlock::sample_rate);
}
std::int64_t normalized_audio_time(std::int64_t input_sample, int input_rate,
                                  std::int64_t origin_us, std::int64_t clock_base) {
    // Cancel the whole-second absolute origin before scaling. The remainders
    // are exactly representable because the common base includes microseconds.
    const auto seconds = audio_time_difference(input_sample / input_rate, origin_us / AV_TIME_BASE);
    const auto input_fraction = audio_time_scale(input_sample % input_rate, clock_base / input_rate);
    const auto origin_fraction = audio_time_scale(origin_us % AV_TIME_BASE, clock_base / AV_TIME_BASE);
    const auto whole = audio_time_scale(seconds, clock_base);
    return audio_time_difference(audio_time_difference(whole, origin_fraction), -input_fraction);
}
struct AudioTimestampCandidate {
    bool codec_tail = false;
    std::int64_t next_source_sample = AV_NOPTS_VALUE;
    detail::AudioInputFrameClock input_clock;
    std::int64_t first_output_sample = 0;
    VideoAudioDecodeTrace trace;
};
enum class VideoPixelOutput { rgba, layer_rgba, alpha_luma };
enum class AlphaAttach { initial, rewind };
struct VideoAlphaFrame {
    std::shared_ptr<const std::vector<unsigned char>> luma;
    std::int64_t timestamp_us;
    std::uint64_t duration_us;
};
using DecodedUnit = std::variant<VideoFrame, VideoAudioBlock, VideoEnd, VideoAlphaFrame>;

// A session has a stable address for its custom AVIO callback and owns every
// demux/parser/codec/resampler clock belonging to one traversal of the source.
class FfmpegDecodeSession final {
public:
    FfmpegDecodeSession(std::shared_ptr<const ResourceStream> stream, VideoDecodeLimits limits,
                        VideoPixelOutput output = VideoPixelOutput::rgba)
        : stream_(std::move(stream)), limits_(limits), output_(output),
          frame_(av_frame_alloc()), packet_(av_packet_alloc()) {
        validate_video_limits(limits_);
        if (!stream_ || !stream_->size()) throw std::invalid_argument("video resource is missing or empty");
        if (stream_->size() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            throw std::length_error("video resource exceeds signed seek range");
        if (!frame_ || !packet_) throw std::bad_alloc();
        const auto io_bytes = std::min<std::size_t>(32768, stream_->max_read_bytes());
        auto* buffer = static_cast<unsigned char*>(av_malloc(io_bytes));
        if (!buffer) throw std::bad_alloc();
        io_.reset(avio_alloc_context(buffer, static_cast<int>(io_bytes), 0, this, read_callback, nullptr, seek_callback));
        if (!io_) { av_free(buffer); throw std::bad_alloc(); }
        io_->seekable = AVIO_SEEKABLE_NORMAL;
        AVFormatContext* format = avformat_alloc_context();
        if (!format) throw std::bad_alloc();
        format_.reset(format);
        format->pb = io_.get();
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        format->probesize = static_cast<std::int64_t>(std::min<std::size_t>(limits_.max_probe_bytes, INT64_MAX));
        format->max_analyze_duration = 2 * AV_TIME_BASE;
        format->max_streams = 8;
        format->io_open = reject_external_io;
        Dictionary options;
        require_ffmpeg(av_dict_set(&options.value, "format_whitelist", "ogg,mov,asf", 0), "video format policy");
        require_ffmpeg(av_dict_set(&options.value, "codec_whitelist",
            "theora,h264,hevc,mpeg4,wmv3,aac,vorbis,opus,pcm_s16le,wmav2,wmapro,wmalossless", 0), "video codec policy");
        // avformat_open_input owns/frees the supplied context on failure.
        format_.release();
        const auto opened = avformat_open_input(&format, nullptr, nullptr, &options.value);
        format_.reset(format);
        check_io();
        require_ffmpeg(opened, "video container open", true);
        const auto information = avformat_find_stream_info(format_.get(), nullptr);
        check_io();
        require_ffmpeg(information, "video stream information");
        video_index_ = av_find_best_stream(format_.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        require_ffmpeg(video_index_, "video stream selection");
        video_ = open_codec(video_index_, false);
        if (output_ == VideoPixelOutput::layer_rgba
            && (!is_theora() || std::string_view(format_->iformat->name) != "ogg"))
            output_ = VideoPixelOutput::rgba;
        audio_index_ = av_find_best_stream(format_.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (output_ == VideoPixelOutput::alpha_luma
            && (video_->codec_id != AV_CODEC_ID_THEORA || audio_index_ >= 0))
            throw std::invalid_argument("video alpha stream requires silent Theora");
        if (audio_index_ >= 0) {
            audio_ = open_codec(audio_index_, true);
            // FFmpeg 6.1.1 wmalossless: without the frame length prefix the
            // decoder saves a packet and decodes it with data from the next.
            lossless_delayed_packet_ = audio_->codec_id == AV_CODEC_ID_WMALOSSLESS
                && audio_->extradata_size >= 18 && (audio_->extradata[14] & 0x40) == 0;
        } else if (audio_index_ != AVERROR_STREAM_NOT_FOUND) {
            require_ffmpeg(audio_index_, "video audio selection");
        }
        validate_dimensions(video_->width, video_->height);
        metadata_.width = static_cast<unsigned>(video_->width);
        metadata_.height = static_cast<unsigned>(video_->height);
        metadata_.has_audio = static_cast<bool>(audio_);
        if (format_->duration > 0) metadata_.duration_us = static_cast<std::uint64_t>(format_->duration);
        origin_us_ = format_->start_time == AV_NOPTS_VALUE ? 0 : format_->start_time;
        const auto rate = av_guess_frame_rate(format_.get(), format_->streams[video_index_], nullptr);
        if (rate.num > 0 && rate.den > 0)
            default_frame_us_ = static_cast<std::uint64_t>(std::max<std::int64_t>(1,
                rescale_video_time(1, av_inv_q(rate), "video default frame duration rescale overflow")));
    }
    VideoMetadata metadata() const { return metadata_; }
    bool is_theora() const noexcept { return video_->codec_id == AV_CODEC_ID_THEORA; }
    void use_pixel_pool(std::shared_ptr<detail::VideoPixelPool> pool) {
        pixel_pool_ = std::move(pool);
        if (alpha_) alpha_->use_pixel_pool(pixel_pool_);
    }
    void seek_near(std::int64_t position) {
        if (origin_us_ > INT64_MAX - position) throw std::length_error("video seek time overflow");
        const auto target = origin_us_ + position;
        require_ffmpeg(avformat_seek_file(format_.get(), -1, INT64_MIN, target, target, 0), "video fallback seek");
        check_io();
    }
    bool attach_alpha(std::shared_ptr<const ResourceStream> stream, AlphaAttach phase,
                      VideoAlphaEndPolicy alpha_end) {
        if (video_->codec_id != AV_CODEC_ID_THEORA)
            throw std::invalid_argument("video alpha stream requires a Theora picture stream");
        if (phase == AlphaAttach::initial && !stream->size()) return false;
        std::unique_ptr<FfmpegDecodeSession> alpha;
        try {
            alpha = std::make_unique<FfmpegDecodeSession>(std::move(stream), limits_, VideoPixelOutput::alpha_luma);
        } catch (const FfmpegError& error) {
            // Rev3294 Init clears a companion that InitAlpha rejects and keeps
            // its initialized picture stream. A paired rewind is transactional.
            if (phase == AlphaAttach::initial && rejects_media_input(error.status)) return false;
            throw;
        }
        const auto dimensions = alpha->metadata();
        if (dimensions.width != metadata_.width || dimensions.height != metadata_.height)
            throw std::invalid_argument("video alpha dimensions differ from its picture stream");
        alpha->use_pixel_pool(pixel_pool_);
        alpha_ = std::move(alpha);
        alpha_end_ = alpha_end;
        return true;
    }
    DecodedUnit next() {
        for (std::size_t attempts = 0; attempts < limits_.max_packets_per_unit; ++attempts) {
            if (active_index_ >= 0) {
                auto& codec = active_index_ == video_index_ ? video_ : audio_;
                const auto received = avcodec_receive_frame(codec.get(), frame_.get());
                if (received >= 0) {
                    try {
                        auto unit = active_index_ == video_index_ ? video_frame() : audio_frame();
                        av_frame_unref(frame_.get());
                        if (unit) return std::move(*unit);
                    } catch (...) { av_frame_unref(frame_.get()); throw; }
                    continue;
                }
                if (received != AVERROR(EAGAIN) && received != AVERROR_EOF)
                    require_ffmpeg(received, "video frame decode");
                if (received == AVERROR_EOF) {
                    if (active_index_ == video_index_) video_drained_ = true;
                    else audio_drained_ = true;
                }
                active_index_ = -1;
            }
            if (demux_eof_) {
                if (!video_flush_sent_) {
                    require_ffmpeg(avcodec_send_packet(video_.get(), nullptr), "video decoder flush");
                    video_flush_sent_ = true; active_index_ = video_index_; continue;
                }
                if (audio_ && !audio_flush_sent_) {
                    require_ffmpeg(avcodec_send_packet(audio_.get(), nullptr), "video audio decoder flush");
                    if (lossless_delayed_packet_ && !asf_packet_anchor_)
                        asf_packet_anchor_ = asf_packet_pts_;
                    audio_flush_sent_ = true; active_index_ = audio_index_; continue;
                }
                if (!video_drained_ || (audio_ && !audio_drained_))
                    throw std::runtime_error("video decoder did not reach EOF after flush");
                if (swr_) {
                    auto tail = resampler_tail();
                    if (tail) return std::move(*tail);
                }
                return VideoEnd{};
            }
            const auto read = av_read_frame(format_.get(), packet_.get());
            check_io();
            if (read == AVERROR_EOF) { demux_eof_ = true; continue; }
            require_ffmpeg(read, "video packet read");
            const auto index = packet_->stream_index;
            if (packet_->size < 0 || static_cast<std::size_t>(packet_->size) > limits_.max_packet_bytes) {
                av_packet_unref(packet_.get());
                throw std::length_error("video packet byte limit exceeded");
            }
            if (index != video_index_ && index != audio_index_) { av_packet_unref(packet_.get()); continue; }
            // Theora 3.2 defines an empty packet as a duplicate, not a flush.
            // FFmpeg's send/receive API rejects non-null zero-sized packets.
            if (index == video_index_ && video_->codec_id == AV_CODEC_ID_THEORA && packet_->size == 0) {
                try {
                    const auto pts = std::max<std::int64_t>(0, timestamp_value(index, packet_->pts));
                    auto duration = default_frame_us_;
                    if (packet_->duration > 0)
                        duration = static_cast<std::uint64_t>(std::max<std::int64_t>(1,
                            rescale_video_time(packet_->duration, format_->streams[index]->time_base,
                                               "Theora duplicate duration rescale overflow")));
                    if (!duration) throw std::invalid_argument("Theora duplicate has no usable duration");
                    auto repeated = repeat_picture(pts, duration);
                    av_packet_unref(packet_.get());
                    return repeated;
                } catch (...) { av_packet_unref(packet_.get()); throw; }
            }
            const auto sent = avcodec_send_packet(index == video_index_ ? video_.get() : audio_.get(), packet_.get());
            if (sent < 0) {
                const auto diagnostic = "video packet decode (stream=" + std::to_string(index)
                    + ", bytes=" + std::to_string(packet_->size) + ", pts=" + std::to_string(packet_->pts) + ")";
                av_packet_unref(packet_.get());
                require_ffmpeg(sent, diagnostic.c_str());
            }
            const auto packet_pts = packet_->pts == AV_NOPTS_VALUE ? packet_->dts : packet_->pts;
            av_packet_unref(packet_.get());
            if (index == audio_index_ && uses_asf_packet_clock())
                prepare_asf_packet_clock(packet_pts);
            active_index_ = index;
        }
        throw std::length_error("video packet-per-unit limit exceeded");
    }
private:
    bool uses_asf_packet_clock() const noexcept {
        return audio_->codec_id == AV_CODEC_ID_WMALOSSLESS || audio_->codec_id == AV_CODEC_ID_WMAPRO;
    }
    void prepare_asf_packet_clock(std::int64_t pts) {
        if (pts == AV_NOPTS_VALUE || (asf_packet_pts_ && pts <= *asf_packet_pts_))
            throw std::invalid_argument(audio_->codec_id == AV_CODEC_ID_WMAPRO
                ? "ASF WMA Pro audio packet timestamp is missing or non-increasing"
                : "ASF WMA Lossless audio packet timestamp is missing or non-increasing");
        if (!asf_packet_anchor_)
            asf_packet_anchor_ = lossless_delayed_packet_ ? asf_packet_pts_.value_or(pts) : pts;
        asf_packet_pts_ = pts;
    }
    static int reject_external_io(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) noexcept {
        return AVERROR(EPERM);
    }
    static int read_callback(void* opaque, unsigned char* buffer, int amount) noexcept {
        auto& decoder = *static_cast<FfmpegDecodeSession*>(opaque);
        try {
            if (amount <= 0) return AVERROR(EINVAL);
            const auto count = std::min<std::size_t>(static_cast<std::size_t>(amount), decoder.stream_->max_read_bytes());
            const auto got = decoder.stream_->read_at(decoder.position_, buffer, count);
            decoder.position_ += got;
            return got ? static_cast<int>(got) : AVERROR_EOF;
        } catch (...) {
            if (!decoder.io_error_) decoder.io_error_ = std::current_exception();
            return AVERROR(EIO);
        }
    }
    static std::int64_t seek_callback(void* opaque, std::int64_t offset, int whence) noexcept {
        auto& decoder = *static_cast<FfmpegDecodeSession*>(opaque);
        if (whence & AVSEEK_SIZE) return static_cast<std::int64_t>(decoder.stream_->size());
        whence &= ~AVSEEK_FORCE;
        std::int64_t base;
        if (whence == SEEK_SET) base = 0;
        else if (whence == SEEK_CUR) base = static_cast<std::int64_t>(decoder.position_);
        else if (whence == SEEK_END) base = static_cast<std::int64_t>(decoder.stream_->size());
        else return AVERROR(EINVAL);
        if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && offset < -base)) return AVERROR(EINVAL);
        const auto destination = base + offset;
        if (destination < 0 || static_cast<std::uint64_t>(destination) > decoder.stream_->size()) return AVERROR(EINVAL);
        decoder.position_ = static_cast<std::uint64_t>(destination);
        return destination;
    }
    void check_io() {
        if (io_error_) std::rethrow_exception(io_error_);
    }
    Codec open_codec(int index, bool audio) {
        const auto* parameters = format_->streams[index]->codecpar;
        if (audio ? !supported_audio(parameters->codec_id, format_->iformat->name)
                  : !supported_video(parameters->codec_id))
            throw UnsupportedCodec(std::string(audio ? "video audio codec is unsupported: " : "video codec is unsupported: ")
                                         + avcodec_get_name(parameters->codec_id));
        if (!audio) validate_dimensions(parameters->width, parameters->height);
        const auto* decoder = avcodec_find_decoder(parameters->codec_id);
        if (!decoder) throw std::runtime_error("configured video decoder is unavailable");
        Codec context(avcodec_alloc_context3(decoder));
        if (!context) throw std::bad_alloc();
        require_ffmpeg(avcodec_parameters_to_context(context.get(), parameters), "video codec parameters");
        context->pkt_timebase = format_->streams[index]->time_base;
        context->thread_count = 1;
        context->max_pixels = static_cast<std::int64_t>(std::min<std::size_t>(limits_.max_rgba_bytes / 4, INT64_MAX));
        require_ffmpeg(avcodec_open2(context.get(), decoder, nullptr), "video codec open");
        return context;
    }
    void validate_dimensions(int width, int height) const {
        if (width <= 0 || height <= 0 || static_cast<unsigned>(width) > limits_.max_dimension
            || static_cast<unsigned>(height) > limits_.max_dimension || width > INT_MAX / 4)
            throw std::length_error("video frame dimension limit exceeded");
        const auto pixels = static_cast<std::uint64_t>(width) * static_cast<unsigned>(height);
        if (pixels > limits_.max_rgba_bytes / 4)
            throw std::length_error("video RGBA byte limit exceeded");
    }
    std::int64_t timestamp_value(int index, std::int64_t value) const {
        if (value == AV_NOPTS_VALUE)
            throw std::invalid_argument("video frame has no usable presentation timestamp");
        const auto raw = rescale_video_time(value, format_->streams[index]->time_base,
                                           "video presentation timestamp rescale overflow");
        if ((origin_us_ > 0 && raw < INT64_MIN + origin_us_) || (origin_us_ < 0 && raw > INT64_MAX + origin_us_))
            throw std::length_error("video presentation timestamp overflow");
        return raw - origin_us_;
    }
    std::int64_t timestamp(int index) const {
        return timestamp_value(index, frame_->best_effort_timestamp);
    }
    std::shared_ptr<const std::vector<unsigned char>> next_alpha(std::int64_t pts, std::uint64_t duration) {
        if (!alpha_) return {};
        auto unit = alpha_->next();
        // Rev3294 Display leaves the companion wait at EOF and still reads
        // the last decoded Y plane until the main decoder reaches its EOF.
        if (alpha_end_ == VideoAlphaEndPolicy::retain_last_frame
            && std::holds_alternative<VideoEnd>(unit) && last_alpha_) return last_alpha_;
        auto* alpha = std::get_if<VideoAlphaFrame>(&unit);
        if (!alpha || alpha->timestamp_us != pts || alpha->duration_us != duration)
            throw std::invalid_argument("video alpha timing differs from its picture stream");
        return std::move(alpha->luma);
    }
    void apply_alpha(RgbaImage& image, const std::vector<unsigned char>& luma) const {
        if (image.width != metadata_.width || image.height != metadata_.height
            || luma.size() != image.pixels.size() / 4)
            throw std::invalid_argument("video alpha dimensions changed during playback");
        auto* pixels = image.pixels.data();
        for (std::size_t i = 0; i < luma.size(); ++i) pixels[4 * i + 3] = luma[i];
    }
    std::shared_ptr<RgbaImage> allocate_picture(unsigned width, unsigned height) {
        if (pixel_pool_) return pixel_pool_->acquire(width, height);
        auto image = std::make_shared<RgbaImage>();
        image->width = width;
        image->height = height;
        image->pixels.resize(static_cast<std::size_t>(image->width) * image->height * 4);
        return image;
    }
    DecodedUnit repeat_picture(std::int64_t pts, std::uint64_t duration) {
        if (output_ == VideoPixelOutput::alpha_luma) {
            if (!last_alpha_) throw std::invalid_argument("Theora duplicate precedes its reference frame");
            return VideoAlphaFrame{last_alpha_, pts, duration};
        }
        if (!last_video_image_) throw std::invalid_argument("Theora duplicate precedes its reference frame");
        const auto luma = next_alpha(pts, duration);
        if (luma && luma != last_alpha_) {
            auto image = allocate_picture(last_video_image_->width, last_video_image_->height);
            std::copy(last_video_image_->pixels.begin(), last_video_image_->pixels.end(), image->pixels.begin());
            apply_alpha(*image, *luma);
            last_video_image_ = seal_immutable_rgba(image);
            last_alpha_ = luma;
        }
        return VideoFrame{last_video_image_, pts, duration};
    }
    VideoAlphaFrame alpha_frame(const AVPixFmtDescriptor& descriptor, std::int64_t pts,
                               std::uint64_t duration) {
        const auto& channel = descriptor.comp[0];
        if ((descriptor.flags & AV_PIX_FMT_FLAG_RGB) || channel.plane || channel.offset
            || channel.depth != 8 || channel.step != 1 || channel.shift
            || !frame_->data[0] || frame_->linesize[0] < frame_->width)
            throw std::invalid_argument("video alpha stream requires an 8-bit luma plane");
        if (static_cast<unsigned>(frame_->width) != metadata_.width
            || static_cast<unsigned>(frame_->height) != metadata_.height)
            throw std::invalid_argument("video alpha dimensions changed during playback");
        auto luma = pixel_pool_ ? pixel_pool_->acquire_luma(metadata_.width, metadata_.height)
            : std::make_shared<std::vector<unsigned char>>(static_cast<std::size_t>(frame_->width) * frame_->height);
        for (std::size_t y = 0; y < metadata_.height; ++y)
            std::copy_n(frame_->data[0] + y * frame_->linesize[0], frame_->width,
                        luma->data() + y * frame_->width);
        last_alpha_ = std::move(luma);
        return {last_alpha_, pts, duration};
    }
    std::shared_ptr<RgbaImage> color_picture() {
        if (output_ == VideoPixelOutput::layer_rgba && frame_->format == AV_PIX_FMT_YUV420P) {
            auto image = allocate_picture(static_cast<unsigned>(frame_->width), static_cast<unsigned>(frame_->height));
            detail::write_theora_layer_rgba(image->pixels.data(), frame_->width, frame_->height,
                                           frame_->data, frame_->linesize);
            return image;
        }
        auto* converter = sws_getCachedContext(sws_.release(), frame_->width, frame_->height,
                                              static_cast<AVPixelFormat>(frame_->format), frame_->width, frame_->height,
                                              AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        sws_.reset(converter);
        if (!sws_) throw std::runtime_error("video RGBA conversion context failed");
        auto image = allocate_picture(static_cast<unsigned>(frame_->width), static_cast<unsigned>(frame_->height));
        unsigned char* planes[4] = {image->pixels.data(), nullptr, nullptr, nullptr};
        int strides[4] = {frame_->width * 4, 0, 0, 0};
        const auto rows = sws_scale(sws_.get(), frame_->data, frame_->linesize, 0, frame_->height, planes, strides);
        if (rows != frame_->height) throw std::runtime_error("video RGBA conversion returned incomplete frame");
        return image;
    }
    std::optional<DecodedUnit> video_frame() {
        validate_dimensions(frame_->width, frame_->height);
        const auto* descriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame_->format));
        if (!descriptor || (descriptor->flags & AV_PIX_FMT_FLAG_ALPHA))
            throw std::invalid_argument("video alpha pixel formats are unsupported");
        auto duration = default_frame_us_;
        if (frame_->duration > 0)
            duration = static_cast<std::uint64_t>(std::max<std::int64_t>(1,
                rescale_video_time(frame_->duration, format_->streams[video_index_]->time_base,
                                   "video frame duration rescale overflow")));
        if (!duration) throw std::invalid_argument("video frame has no usable duration");
        const auto pts = std::max<std::int64_t>(0, timestamp(video_index_));
        if (output_ == VideoPixelOutput::alpha_luma)
            return alpha_frame(*descriptor, pts, duration);
        auto image = color_picture();
        if (const auto luma = next_alpha(pts, duration)) {
            apply_alpha(*image, *luma);
            last_alpha_ = luma;
        }
        seal_immutable_rgba(image);
        if (video_->codec_id == AV_CODEC_ID_THEORA) last_video_image_ = image;
        return VideoFrame{std::move(image), pts, duration};
    }
    std::optional<DecodedUnit> audio_frame() {
        if (frame_->sample_rate <= 0 || frame_->sample_rate > 192000 || frame_->nb_samples <= 0
            || frame_->ch_layout.nb_channels <= 0 || frame_->ch_layout.nb_channels > 8)
            throw std::invalid_argument("video audio frame parameters are invalid");
        if (!swr_) {
            SwrContext* converter = nullptr;
            const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            const auto configured = swr_alloc_set_opts2(&converter, &stereo, AV_SAMPLE_FMT_S16, VideoAudioBlock::sample_rate,
                                                        &frame_->ch_layout, static_cast<AVSampleFormat>(frame_->format),
                                                        frame_->sample_rate, 0, nullptr);
            swr_.reset(converter);
            require_ffmpeg(configured, "video audio conversion configuration");
            require_ffmpeg(swr_init(swr_.get()), "video audio converter initialization");
            require_ffmpeg(av_channel_layout_copy(&source_audio_layout_.value, &frame_->ch_layout), "video audio channel layout");
            source_audio_rate_ = frame_->sample_rate; source_audio_format_ = frame_->format;
            // The LCM represents swresample's delay without rounding it to an
            // input sample first, including fractional resampling phase.
            audio_clock_base_ = std::lcm<std::int64_t>(
                std::lcm<std::int64_t>(source_audio_rate_, VideoAudioBlock::sample_rate), AV_TIME_BASE);
        } else if (frame_->sample_rate != source_audio_rate_ || frame_->format != source_audio_format_
                   || av_channel_layout_compare(&source_audio_layout_.value, &frame_->ch_layout) != 0)
            throw std::invalid_argument("video audio format changes are unsupported");
        const auto capacity = swr_get_out_samples(swr_.get(), frame_->nb_samples);
        require_ffmpeg(capacity, "video audio output extent");
        if (static_cast<std::size_t>(capacity) > limits_.max_pcm_frames_per_block)
            throw std::length_error("video PCM block frame limit exceeded");
        const auto clock = audio_timestamp_candidate();
        VideoAudioBlock block; block.timestamp_us = pcm_timestamp_us(clock.first_output_sample);
        block.decode_trace = clock.trace;
        block.stereo.resize(static_cast<std::size_t>(capacity) * 2);
        unsigned char* output = reinterpret_cast<unsigned char*>(block.stereo.data());
        const auto count = swr_convert(swr_.get(), &output, capacity,
                                      const_cast<const unsigned char**>(frame_->extended_data), frame_->nb_samples);
        require_ffmpeg(count, "video audio sample conversion");
        block.decode_trace->output_samples = count;
        block.stereo.resize(static_cast<std::size_t>(count) * 2);
        if (clock.first_output_sample > INT64_MAX - count)
            throw std::length_error("video audio sample extent overflow");
        next_audio_source_sample_ = clock.next_source_sample;
        next_audio_input_sample_ = clock.input_clock.end;
        previous_audio_input_clock_ = clock.input_clock;
        if (clock.codec_tail) wmav2_tail_consumed_ = true;
        asf_packet_anchor_.reset();
        next_audio_output_sample_ = clock.first_output_sample + count;
        if (!count) return std::nullopt;
        return DecodedUnit{std::move(block)};
    }
    std::optional<DecodedUnit> resampler_tail() {
        const auto capacity = swr_get_out_samples(swr_.get(), 0);
        require_ffmpeg(capacity, "video audio tail extent");
        if (static_cast<std::size_t>(capacity) > limits_.max_pcm_frames_per_block)
            throw std::length_error("video audio tail frame limit exceeded");
        if (!next_audio_output_sample_) throw std::logic_error("video audio tail has no accepted sample clock");
        VideoAudioBlock block; block.timestamp_us = pcm_timestamp_us(*next_audio_output_sample_);
        VideoAudioDecodeTrace trace;
        trace.resampler_tail = true; trace.stream_index = audio_index_;
        const auto timebase = format_->streams[audio_index_]->time_base;
        trace.time_base_num = timebase.num; trace.time_base_den = timebase.den;
        trace.input_rate = source_audio_rate_; trace.origin_us = origin_us_;
        trace.clock_base = audio_clock_base_; trace.delay = swr_get_delay(swr_.get(), audio_clock_base_);
        trace.first_output_sample = *next_audio_output_sample_;
        trace.previous_output_end = next_audio_output_sample_;
        block.decode_trace = trace;
        block.stereo.resize(static_cast<std::size_t>(capacity) * 2);
        unsigned char* output = reinterpret_cast<unsigned char*>(block.stereo.data());
        const auto count = swr_convert(swr_.get(), &output, capacity, nullptr, 0);
        require_ffmpeg(count, "video audio tail conversion");
        block.decode_trace->output_samples = count;
        if (!count) { swr_.reset(); return std::nullopt; }
        block.stereo.resize(static_cast<std::size_t>(count) * 2);
        if (*next_audio_output_sample_ > INT64_MAX - count)
            throw std::length_error("video audio tail sample extent overflow");
        *next_audio_output_sample_ += count;
        return DecodedUnit{std::move(block)};
    }
    AudioTimestampCandidate audio_timestamp_candidate() const {
        const auto timebase = format_->streams[audio_index_]->time_base;
        if (timebase.num <= 0 || timebase.den <= 0)
            throw std::invalid_argument("video audio timestamp time base is invalid");
        const bool asf_wmav2 = audio_->codec_id == AV_CODEC_ID_WMAV2;
        const bool asf_lossless = audio_->codec_id == AV_CODEC_ID_WMALOSSLESS;
        const bool packet_clock = uses_asf_packet_clock();
        if ((asf_wmav2 || packet_clock) && (timebase.num != 1 || timebase.den != 1000))
            throw std::invalid_argument("ASF audio timestamps require a millisecond time base");
        // FFmpeg 6.1.1 ff_wma_get_frame_len_bits for version 2.
        const int codec_block = source_audio_rate_ <= 16000 ? 512 : source_audio_rate_ <= 22050 ? 1024 : 2048;
        const auto observed_pts = frame_->best_effort_timestamp;
        const auto pts = packet_clock ? asf_packet_anchor_.value_or(AV_NOPTS_VALUE) : observed_pts;
        const bool codec_tail = pts == AV_NOPTS_VALUE && asf_wmav2 && demux_eof_ && audio_flush_sent_
            && !wmav2_tail_consumed_ && previous_audio_input_clock_ && frame_->nb_samples == codec_block;
        const bool packet_continuation = pts == AV_NOPTS_VALUE && packet_clock && previous_audio_input_clock_;
        if (pts == AV_NOPTS_VALUE && !codec_tail && !packet_continuation)
            throw std::invalid_argument("video frame has no usable presentation timestamp");
        AudioTimestampCandidate result;
        result.codec_tail = codec_tail;
        result.next_source_sample = next_audio_source_sample_;
        detail::AudioSourceFrameClock source_clock;
        source_clock.samples = frame_->nb_samples;
        detail::AudioInputClockSelection selection;
        if (codec_tail || packet_continuation) {
            // Frames after a packet anchor have only a decoded sample count.
            // The existing WMAv2 drain block has the same continuation.
            const auto& prior = *previous_audio_input_clock_;
            source_clock.tick = prior.source.tick;
            source_clock.sample = prior.end;
            source_clock.timestamp_sample = prior.end;
            selection.frame = {source_clock, prior.end, detail::audio_clock_add(prior.end, frame_->nb_samples)};
        } else {
            // av_rescale_delta forms a source-tick uncertainty window using 2*PTS
            // and sample-domain endpoints. Bound those operands before calling the
            // fixed API, instead of allowing signed overflow on malformed input.
            if (pts < (INT64_MIN + 1) / 2 || pts > (INT64_MAX - 1) / 2)
                throw std::length_error("video audio source timestamp window overflow");
            const AVRational input_samples{1, source_audio_rate_};
            const auto lower = av_rescale_q_rnd(2 * pts - 1, timebase, input_samples, AV_ROUND_DOWN);
            const auto upper = av_rescale_q_rnd(2 * pts + 1, timebase, input_samples, AV_ROUND_UP);
            constexpr auto window_limit = INT64_MAX / 4;
            if (lower < -window_limit || lower > window_limit || upper < -window_limit || upper > window_limit)
                throw std::length_error("video audio sample timestamp window overflow");
            // This API preserves known nb_samples across a coarse stream timebase;
            // a genuine discontinuity outside its tick window remains a new PTS.
            const auto source_start = av_rescale_delta(timebase, pts, input_samples, frame_->nb_samples,
                                                       &result.next_source_sample, input_samples);
            const auto timestamp_sample = av_rescale_q(pts, timebase, input_samples);
            if (source_start == INT64_MIN || timestamp_sample == INT64_MIN)
                throw std::length_error("video audio source sample rescale overflow");
            source_clock.tick = pts; source_clock.sample = source_start;
            source_clock.timestamp_sample = timestamp_sample;
            if (frame_->duration > 0) {
                const auto end_tick = detail::audio_clock_add(pts, frame_->duration);
                const auto end_sample = av_rescale_q(end_tick, timebase, input_samples);
                if (end_sample == INT64_MIN)
                    throw std::length_error("video audio source duration rescale overflow");
                source_clock.end_tick = end_tick; source_clock.end_sample = end_sample;
            }
            if (asf_wmav2 || packet_clock) {
                // WMAv2 superframes and length-prefixed lossless packets may
                // complete one frame carried over from the preceding packet.
                std::int64_t packet_overlap = asf_wmav2 ? codec_block
                    : (lossless_delayed_packet_ ? 0 : frame_->nb_samples);
                // WMA Pro suppresses its priming frame and can carry a second
                // transform frame across the ASF packet boundary. The packet
                // time can lead continuous PCM by those two frame lengths.
                if (audio_->codec_id == AV_CODEC_ID_WMAPRO)
                    packet_overlap = std::int64_t{2} * frame_->nb_samples;
                // Delayed lossless packet anchors can differ from exact PCM
                // positions by more than one millisecond tick.
                const auto rounding_ms = asf_lossless ? 2 : 1;
                const auto rounding_samples = (source_audio_rate_ * rounding_ms + 999) / 1000;
                selection = detail::select_asf_audio_packet_clock(source_clock, previous_audio_input_clock_,
                                                                  packet_overlap + rounding_samples);
            } else {
                selection = detail::select_audio_input_clock(source_clock, previous_audio_input_clock_);
            }
        }
        result.input_clock = selection.frame;
        if (packet_clock) result.next_source_sample = selection.frame.end;
        const auto input_start = selection.frame.start;
        const auto input_time = normalized_audio_time(input_start, source_audio_rate_, origin_us_, audio_clock_base_);
        const auto delay = swr_get_delay(swr_.get(), audio_clock_base_);
        const auto normalized = audio_time_difference(input_time, delay);
        // Keep one integer output-sample rounding at the public PCM boundary.
        // Microseconds encode this sample index; they never accumulate duration.
        result.first_output_sample = rescale_audio_time(normalized, VideoAudioBlock::sample_rate, audio_clock_base_);
        auto& trace = result.trace;
        trace.stream_index = audio_index_;
        if (observed_pts != AV_NOPTS_VALUE) trace.best_effort_timestamp = observed_pts;
        if (frame_->pts != AV_NOPTS_VALUE) trace.frame_pts = frame_->pts;
        if (frame_->pkt_dts != AV_NOPTS_VALUE) trace.frame_dts = frame_->pkt_dts;
        trace.time_base_num = timebase.num; trace.time_base_den = timebase.den;
        trace.input_rate = source_audio_rate_; trace.input_samples = frame_->nb_samples;
        if (next_audio_input_sample_ != AV_NOPTS_VALUE) trace.input_clock_before = next_audio_input_sample_;
        trace.input_start_sample = input_start; trace.input_clock_after = result.input_clock.end;
        trace.origin_us = origin_us_; trace.clock_base = audio_clock_base_;
        trace.delay = delay; trace.normalized_time = normalized;
        trace.first_output_sample = result.first_output_sample;
        trace.previous_output_end = next_audio_output_sample_;
        trace.frame_duration = frame_->duration; trace.frame_flags = frame_->flags;
        if (!codec_tail) trace.source_input_sample = source_clock.sample;
        trace.source_duration_end_sample = source_clock.end_sample;
        trace.input_correction_samples = selection.correction; trace.explicit_gap_samples = selection.explicit_gap;
        return result;
    }
    std::shared_ptr<const ResourceStream> stream_;
    VideoDecodeLimits limits_;
    VideoPixelOutput output_;
    std::unique_ptr<FfmpegDecodeSession> alpha_;
    std::uint64_t position_ = 0;
    std::exception_ptr io_error_;
    std::unique_ptr<AVIOContext, IoDelete> io_;
    std::unique_ptr<AVFormatContext, FormatDelete> format_;
    Codec video_, audio_;
    std::unique_ptr<AVFrame, FrameDelete> frame_;
    std::unique_ptr<AVPacket, PacketDelete> packet_;
    std::unique_ptr<SwsContext, SwsDelete> sws_;
    std::unique_ptr<SwrContext, SwrDelete> swr_;
    ChannelLayout source_audio_layout_;
    VideoMetadata metadata_;
    std::shared_ptr<detail::VideoPixelPool> pixel_pool_;
    std::shared_ptr<const RgbaImage> last_video_image_;
    std::shared_ptr<const std::vector<unsigned char>> last_alpha_;
    VideoAlphaEndPolicy alpha_end_ = VideoAlphaEndPolicy::require_matching_frames;
    int video_index_ = -1, audio_index_ = -1, active_index_ = -1;
    int source_audio_rate_ = 0, source_audio_format_ = -1;
    std::int64_t origin_us_ = 0, audio_clock_base_ = 0;
    std::int64_t next_audio_input_sample_ = AV_NOPTS_VALUE;
    std::int64_t next_audio_source_sample_ = AV_NOPTS_VALUE;
    std::optional<detail::AudioInputFrameClock> previous_audio_input_clock_;
    bool wmav2_tail_consumed_ = false;
    bool lossless_delayed_packet_ = false;
    std::optional<std::int64_t> asf_packet_pts_, asf_packet_anchor_;
    std::optional<std::int64_t> next_audio_output_sample_;
    std::uint64_t default_frame_us_ = 0;
    bool demux_eof_ = false, video_flush_sent_ = false, audio_flush_sent_ = false;
    bool video_drained_ = false, audio_drained_ = false;
};
class FfmpegVideoDecoder final : public detail::ResourceVideoDecoder {
public:
    FfmpegVideoDecoder(std::shared_ptr<const ResourceStream> stream, VideoDecodeLimits limits,
                      std::unique_ptr<ResourceStream> alpha_stream, VideoAlphaEndPolicy alpha_end,
                      VideoPixelOutput output = VideoPixelOutput::rgba)
        : stream_(std::move(stream)), alpha_stream_(std::move(alpha_stream)), limits_(limits),
          alpha_end_(alpha_end), output_(output), session_(std::make_unique<FfmpegDecodeSession>(stream_, limits_, output_)) {
        if (alpha_stream_ && !session_->attach_alpha(alpha_stream_, AlphaAttach::initial, alpha_end_))
            alpha_stream_.reset();
    }
    VideoMetadata metadata() const override { return session_->metadata(); }
    bool threaded_layer() const noexcept override { return session_->is_theora(); }
    bool has_alpha_companion() const noexcept override { return bool(alpha_stream_); }
    void use_pixel_pool(std::shared_ptr<detail::VideoPixelPool> pool) override {
        pool_ = std::move(pool);
        session_->use_pixel_pool(pool_);
    }
    void seek_near(std::int64_t position) { session_->seek_near(position); }
    VideoDecodedUnit next() override {
        auto unit = session_->next();
        if (auto* picture = std::get_if<VideoFrame>(&unit)) return std::move(*picture);
        if (auto* audio = std::get_if<VideoAudioBlock>(&unit)) return std::move(*audio);
        return std::get<VideoEnd>(unit);
    }
    void rewind() override {
        // A timestamp seek is not an initial demux/parser reset. In FFmpeg
        // 6.1.1 an EOS-only Vorbis data page can retain the previous packet's
        // block size after Ogg seek, changing the first PCM timestamp. Reopen
        // through the same bounded source and public APIs instead. Preparation
        // has its own cursor/IO error/codec clocks; failure leaves this session
        // untouched. The successful pointer swap also preserves callback
        // addresses and immediately retires the old session.
        auto candidate = std::make_unique<FfmpegDecodeSession>(stream_, limits_, output_);
        candidate->use_pixel_pool(pool_);
        if (alpha_stream_) candidate->attach_alpha(alpha_stream_, AlphaAttach::rewind, alpha_end_);
        session_.swap(candidate);
    }
private:
    std::shared_ptr<const ResourceStream> stream_, alpha_stream_;
    std::shared_ptr<detail::VideoPixelPool> pool_;
    VideoDecodeLimits limits_;
    VideoAlphaEndPolicy alpha_end_;
    VideoPixelOutput output_;
    std::unique_ptr<FfmpegDecodeSession> session_;
};
class ResumedMovie final : public VideoDecoder {
public:
    ResumedMovie(std::unique_ptr<FfmpegVideoDecoder> decoder, std::int64_t start, std::size_t limit)
        : decoder_(std::move(decoder)), start_(start), limit_(limit) { rewind_to_start(); }
    VideoMetadata metadata() const override {
        auto value = decoder_->metadata();
        if (value.duration_us) *value.duration_us -= std::min(*value.duration_us, static_cast<std::uint64_t>(start_));
        return value;
    }
    VideoDecodedUnit next() override {
        for (std::size_t i = 0; i < limit_; ++i) {
            auto unit = decoder_->next();
            if (auto* picture = std::get_if<VideoFrame>(&unit)) {
                if (picture->timestamp_us < start_) {
                    const auto trim = static_cast<std::uint64_t>(start_ - picture->timestamp_us);
                    if (picture->duration_us <= trim) continue;
                    picture->duration_us -= trim;
                    picture->timestamp_us = start_;
                }
                picture->timestamp_us -= start_;
            } else if (auto* audio = std::get_if<VideoAudioBlock>(&unit)) {
                if (audio->timestamp_us < start_) {
                    const auto delta = static_cast<std::uint64_t>(start_) - static_cast<std::uint64_t>(audio->timestamp_us);
                    const auto count = audio->stereo.size() / 2;
                    if (delta >= (count * UINT64_C(1000000) + 47999) / 48000) continue;
                    const auto trim = (delta * 48000 + 999999) / 1000000;
                    if (trim >= count) continue;
                    audio->stereo.erase(audio->stereo.begin(), audio->stereo.begin() + static_cast<std::ptrdiff_t>(trim * 2));
                    audio->timestamp_us = start_;
                }
                audio->timestamp_us -= start_;
            }
            return unit;
        }
        throw std::length_error("video fallback preroll budget exceeded");
    }
    void rewind() override { decoder_->rewind(); rewind_to_start(); }
private:
    void rewind_to_start() {
        // Some demuxers have no timestamp index. Restart their bounded source
        // and discard the preroll through the same decoder.
        try { decoder_->seek_near(start_); }
        catch (const FfmpegError&) { decoder_->rewind(); }
    }
    std::unique_ptr<FfmpegVideoDecoder> decoder_;
    std::int64_t start_;
    std::size_t limit_;
};
#endif
}
bool detail::rejected_video_input(const std::exception& error) noexcept {
#ifdef SELENIS_VIDEO_FFMPEG
    if (dynamic_cast<const UnsupportedCodec*>(&error)) return true;
    // libavformat can return EINVAL when the format whitelist rejects a
    // recognized container. Do not suppress argument errors in other stages.
    if (const auto* ff = dynamic_cast<const FfmpegError*>(&error))
        return rejects_media_input(ff->status) || (ff->container_open && ff->status == AVERROR(EINVAL));
#else
    (void)error;
#endif
    return false;
}
std::unique_ptr<VideoDecoder> open_fullscreen_video_fallback(std::shared_ptr<const ResourceStream> stream,
        VideoDecodeLimits limits, std::uint64_t position_us) {
    validate_video_limits(limits);
#ifdef SELENIS_VIDEO_FFMPEG
    if (position_us > INT64_MAX) throw std::out_of_range("video fallback position is outside the media clock");
    auto decoder = std::make_unique<FfmpegVideoDecoder>(std::move(stream), limits, nullptr,
        VideoAlphaEndPolicy::require_matching_frames);
    if (!position_us) return decoder;
    return std::make_unique<ResumedMovie>(std::move(decoder), static_cast<std::int64_t>(position_us), limits.max_packets_per_unit);
#else
    (void)stream; (void)position_us;
    throw std::runtime_error("FFmpeg video decoding is not enabled in this build");
#endif
}
bool video_ffmpeg_available() noexcept {
#ifdef SELENIS_VIDEO_FFMPEG
    return true;
#else
    return false;
#endif
}
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream, VideoDecodeLimits limits) {
    return open_video_decoder(std::move(stream), limits, {});
}
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream, VideoDecodeLimits limits,
                                               std::unique_ptr<ResourceStream> alpha_stream) {
    return open_video_decoder(std::move(stream), limits, std::move(alpha_stream),
                              VideoAlphaEndPolicy::require_matching_frames);
}
std::unique_ptr<VideoDecoder> open_video_decoder(std::unique_ptr<ResourceStream> stream, VideoDecodeLimits limits,
                                               std::unique_ptr<ResourceStream> alpha_stream,
                                               VideoAlphaEndPolicy alpha_end) {
    return detail::open_resource_video_decoder(std::move(stream), limits, std::move(alpha_stream), alpha_end,
                                               detail::VideoResourceUse::ordinary);
}
std::unique_ptr<VideoDecoder> detail::open_resource_video_decoder(std::unique_ptr<ResourceStream> stream,
        VideoDecodeLimits limits, std::unique_ptr<ResourceStream> alpha_stream, VideoAlphaEndPolicy alpha_end,
        VideoResourceUse use) {
    validate_video_limits(limits);
#ifdef SELENIS_VIDEO_FFMPEG
    const auto output = use == VideoResourceUse::named_layer ? VideoPixelOutput::layer_rgba : VideoPixelOutput::rgba;
    return std::make_unique<FfmpegVideoDecoder>(std::move(stream), limits, std::move(alpha_stream), alpha_end, output);
#else
    (void)use;
    (void)stream;
    (void)alpha_stream;
    (void)alpha_end;
    throw std::runtime_error("FFmpeg video decoding is not enabled in this build");
#endif
}
}
