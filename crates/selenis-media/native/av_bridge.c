// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg public ABI boundary. Keep AV* layouts in the translation unit built
// against the selected target headers. Resource ownership and playback stay
// with Rust. No native thread or asynchronous callback is created here.
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#if LIBAVUTIL_VERSION_MAJOR < 58
#error "selenis-media requires FFmpeg 6 or newer"
#endif
enum { ROLE_FULL = 0, ROLE_LAYER = 1, ROLE_ALPHA = 2, ROLE_AUDIO_CURSOR = 3 };
enum { UNIT_END = 0, UNIT_RGBA = 1, UNIT_YUV420 = 2, UNIT_ALPHA = 3, UNIT_AUDIO = 4,
       UNIT_AUDIO_END = 5, UNIT_INTERLEAVE_LIMIT = 6 };
/* Keep a bounded number of compressed packets on the same decoder. Reading
 * ahead for an audio timestamp must not advance or drop decoded pictures. */
enum { SAVED_PACKETS = 256, SAVED_BYTES = 8 * 1024 * 1024 };
typedef struct {
    int width, height, audio;
    int64_t duration_us;
} SelAvInfo;
typedef struct {
    const uint8_t *bytes;
    size_t length;
    int64_t pts_us, duration_us;
} SelAvUnit;
typedef struct SelAv {
    AVFormatContext *format;
    struct SelAv *cursor;
    uint64_t audio_packets, sent_audio;
    AVIOContext *io;
    AVCodecContext *video, *audio;
    AVPacket *packet;
    AVPacket *deferred[SAVED_PACKETS];
    size_t deferred_bytes, costs[SAVED_PACKETS];
    unsigned first, queued;
    int resume_video;
    AVPacket *pending_packet;
    AVFrame *frame;
    struct SwsContext *sws;
    SwrContext *swr;
    AVChannelLayout channel_layout;
    int audio_rate, audio_format, role;
    int vi, ai, active, eof, flushed_video, flushed_audio, finished;
    int width, height;
    int64_t origin_us, frame_us, next_video_us, audio_position;
    int64_t packet_anchor, previous_packet, rescale_delta;
    int delayed_wma;
    uint8_t *picture, *samples;
    unsigned int picture_cap, samples_cap;
    size_t picture_size;
    int picture_kind;
} SelAv;

static int deny_io(AVFormatContext *fmt, AVIOContext **io, const char *url, int flags, AVDictionary **opts) {
    (void)fmt; (void)io; (void)url; (void)flags; (void)opts;
    return AVERROR(EPERM);
}
void sel_av_close(SelAv *s) {
    if (!s) return;
    sel_av_close(s->cursor);
    av_frame_free(&s->frame);
    av_packet_free(&s->packet);
    av_packet_free(&s->pending_packet);
    for (unsigned i = 0; i < SAVED_PACKETS; ++i) av_packet_free(&s->deferred[i]);
    sws_freeContext(s->sws);
    swr_free(&s->swr);
    av_channel_layout_uninit(&s->channel_layout);
    avcodec_free_context(&s->video);
    avcodec_free_context(&s->audio);
    avformat_close_input(&s->format);
    if (s->io) {
        av_freep(&s->io->buffer);
        avio_context_free(&s->io);
    }
    av_freep(&s->picture);
    av_freep(&s->samples);
    av_free(s);
}
int sel_av_error(int code, char *out, size_t len) { return av_strerror(code,out,len); }

static int is_size(int w, int h) {
    return w > 0 && w <= 4096 && h > 0 && h <= 4096;
}
static int init_codec(SelAv *s, int index, AVCodecContext **out, int audio) {
    AVStream *stream = s->format->streams[index];
    AVCodecParameters *p = stream->codecpar;
    enum AVCodecID id = p->codec_id;
    if (stream->time_base.num <= 0 || stream->time_base.den <= 0) return AVERROR_INVALIDDATA;
    if (audio) {
        int asf = !strcmp(s->format->iformat->name, "asf");
        if (id != AV_CODEC_ID_AAC && id != AV_CODEC_ID_VORBIS &&
            id != AV_CODEC_ID_OPUS && id != AV_CODEC_ID_PCM_S16LE &&
            !(asf && (id == AV_CODEC_ID_WMAV2 || id == AV_CODEC_ID_WMAPRO ||
                      id == AV_CODEC_ID_WMALOSSLESS))) return AVERROR_DECODER_NOT_FOUND;
    } else {
        if (!is_size(p->width,p->height)) return AVERROR_INVALIDDATA;
        if (id != AV_CODEC_ID_THEORA && id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC &&
            id != AV_CODEC_ID_MPEG4 && id != AV_CODEC_ID_WMV3) return AVERROR_DECODER_NOT_FOUND;
    }
    const AVCodec *decoder = avcodec_find_decoder(id);
    if (!decoder) return AVERROR_DECODER_NOT_FOUND;
    *out = avcodec_alloc_context3(decoder);
    if (!*out) return AVERROR(ENOMEM);
    int rc = avcodec_parameters_to_context(*out,p);
    if (rc < 0) return rc;
    (*out)->pkt_timebase = stream->time_base;
    (*out)->thread_count = 1;
    (*out)->max_pixels = 4096 * 4096;
    return avcodec_open2(*out,decoder,NULL);
}

int sel_av_open(void *opaque, int (*read_cb)(void*,uint8_t*,int),
                int64_t (*seek_cb)(void*,int64_t,int), int role,
                SelAvInfo *info, SelAv **result) {
    *result = NULL;
    int rc = AVERROR(ENOMEM);
    SelAv *s = av_mallocz(sizeof(*s));
    AVDictionary *opts = NULL;
    if (!s) return rc;
    s->active = -1;
    s->role = role;
    s->packet_anchor = s->previous_packet = s->rescale_delta = s->audio_position = AV_NOPTS_VALUE;
    s->frame = av_frame_alloc();
    s->packet = av_packet_alloc();
    if (!s->frame || !s->packet) goto fail;
    uint8_t *buffer = av_malloc(32768);
    if (!buffer) goto fail;
    s->io = avio_alloc_context(buffer,32768,0,opaque,read_cb,NULL,seek_cb);
    if (!s->io) { av_free(buffer); goto fail; }
    s->io->seekable = AVIO_SEEKABLE_NORMAL;
    s->format = avformat_alloc_context();
    if (!s->format) goto fail;
    s->format->pb = s->io;
    s->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    s->format->io_open = deny_io;
    s->format->probesize = 2 * 1024 * 1024;
    s->format->max_analyze_duration = 2 * AV_TIME_BASE;
    s->format->max_streams = 8;
    rc = av_dict_set(&opts,"format_whitelist","ogg,mov,asf",0);
    if (rc < 0) goto fail;
    rc = av_dict_set(&opts,"codec_whitelist",
        "theora,h264,hevc,mpeg4,wmv3,aac,vorbis,opus,pcm_s16le,wmav2,wmapro,wmalossless",0);
    if (rc < 0) goto fail;
    rc = avformat_open_input(&s->format,NULL,NULL,&opts);
    av_dict_free(&opts);
    if (rc < 0) goto fail;
    rc = avformat_find_stream_info(s->format,NULL);
    if (rc < 0) goto fail;
    s->vi = av_find_best_stream(s->format,AVMEDIA_TYPE_VIDEO,-1,-1,NULL,0);
    if (s->vi < 0) { rc = s->vi; goto fail; }
    if (role != ROLE_AUDIO_CURSOR) {
        rc = init_codec(s,s->vi,&s->video,0);
        if (rc < 0) goto fail;
    }
    s->ai = av_find_best_stream(s->format,AVMEDIA_TYPE_AUDIO,-1,-1,NULL,0);
    if (s->ai < 0 && s->ai != AVERROR_STREAM_NOT_FOUND) { rc = s->ai; goto fail; }
    if (role == ROLE_AUDIO_CURSOR) {
        if (s->ai < 0) { rc = AVERROR_STREAM_NOT_FOUND; goto fail; }
        *result = s;
        return 0;
    }
    if (role == ROLE_ALPHA && (s->video->codec_id != AV_CODEC_ID_THEORA || s->ai >= 0)) {
        rc = AVERROR_INVALIDDATA; goto fail;
    }
    if (role == ROLE_LAYER && (s->video->codec_id != AV_CODEC_ID_THEORA ||
        strcmp(s->format->iformat->name,"ogg"))) s->role = ROLE_FULL;
    if (s->ai >= 0) {
        rc = init_codec(s,s->ai,&s->audio,1);
        if (rc < 0) goto fail;
        s->delayed_wma = s->audio->codec_id == AV_CODEC_ID_WMALOSSLESS &&
            s->audio->extradata_size >= 18 && !(s->audio->extradata[14] & 0x40);
    }
    s->width = info->width = s->video->width;
    s->height = info->height = s->video->height;
    if (!is_size(s->width,s->height)) { rc = AVERROR_INVALIDDATA; goto fail; }
    info->audio = (s->audio != NULL);
    info->duration_us = s->format->duration > 0 ? s->format->duration : 0;
    s->origin_us = s->format->start_time == AV_NOPTS_VALUE ? 0 : s->format->start_time;
    AVRational fps = av_guess_frame_rate(s->format,s->format->streams[s->vi],NULL);
    s->frame_us = 33333;
    if (fps.num > 0 && fps.den > 0) {
        int64_t duration = av_rescale_q(1,av_inv_q(fps),AV_TIME_BASE_Q);
        if (duration > 0) s->frame_us = duration;
    }
    *result = s;
    return 0;
fail:
    av_dict_free(&opts);
    sel_av_close(s);
    return rc;
}

static int video_time(SelAv *s, SelAvUnit *unit, int64_t pts, int64_t duration) {
    AVRational tb = s->format->streams[s->vi]->time_base;
    int64_t current = s->next_video_us;
    if (pts != AV_NOPTS_VALUE) {
        int64_t raw = av_rescale_q(pts,tb,AV_TIME_BASE_Q);
        if (raw == INT64_MIN || (s->origin_us > 0 && raw < INT64_MIN+s->origin_us) ||
            (s->origin_us < 0 && raw > INT64_MAX+s->origin_us)) return AVERROR_INVALIDDATA;
        current = raw-s->origin_us;
        if (current < 0) current = 0;
    }
    int64_t dt = duration > 0 ? av_rescale_q(duration,tb,AV_TIME_BASE_Q) : s->frame_us;
    if (dt <= 0 || current > INT64_MAX-dt) return AVERROR_INVALIDDATA;
    unit->pts_us = current;
    unit->duration_us = dt;
    s->next_video_us = current+dt;
    return 0;
}
static int video_unit(SelAv *s, SelAvUnit *unit) {
    AVFrame *f = s->frame;
    if (f->width != s->width || f->height != s->height || !f->data[0]) return AVERROR_INVALIDDATA;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((enum AVPixelFormat)f->format);
    if (!desc || (desc->flags & AV_PIX_FMT_FLAG_ALPHA)) return AVERROR_INVALIDDATA;
    int rc = video_time(s,unit,f->best_effort_timestamp,f->duration);
    if (rc < 0) return rc;
    int w = f->width, h = f->height;
    size_t pixels = (size_t)w*h;
    size_t bytes = pixels*4;
    int kind = UNIT_RGBA;
    if (s->role == ROLE_ALPHA || s->role == ROLE_LAYER) {
        if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) return AVERROR_INVALIDDATA;
        kind = s->role == ROLE_ALPHA ? UNIT_ALPHA : UNIT_YUV420;
        bytes = pixels + (kind == UNIT_ALPHA ? 0 : 2u*((w+1)/2)*((h+1)/2));
    }
    av_fast_malloc(&s->picture,&s->picture_cap,bytes+AV_INPUT_BUFFER_PADDING_SIZE);
    if (!s->picture) return AVERROR(ENOMEM);
    if (kind == UNIT_RGBA) {
        s->sws = sws_getCachedContext(s->sws,w,h,(enum AVPixelFormat)f->format,w,h,
                                      AV_PIX_FMT_RGBA,SWS_BILINEAR,NULL,NULL,NULL);
        if (!s->sws) return AVERROR(ENOMEM);
        uint8_t *dst[4] = {s->picture,NULL,NULL,NULL};
        int strides[4] = {w*4,0,0,0};
        rc = sws_scale(s->sws,(const uint8_t* const*)f->data,f->linesize,0,h,dst,strides);
        if (rc != h) return AVERROR_INVALIDDATA;
    } else {
        uint8_t *dst = s->picture;
        int planes = kind == UNIT_ALPHA ? 1 : 3;
        for (int i=0; i<planes; ++i) {
            int cols = i ? (w+1)/2 : w, rows = i ? (h+1)/2 : h;
            int stride = f->linesize[i];
            if (!f->data[i] || (stride < cols && stride > -cols)) return AVERROR_INVALIDDATA;
            if (stride == cols) {
                size_t n = (size_t)cols * rows;
                memcpy(dst, f->data[i], n);
                dst += n;
                continue;
            }
            for (int y=0; y<rows; ++y) {
                memcpy(dst,f->data[i]+(ptrdiff_t)y*stride,(size_t)cols);
                dst += cols;
            }
        }
    }
    s->picture_size = unit->length = bytes;
    unit->bytes = s->picture;
    s->picture_kind = kind;
    return kind;
}

static int packet_clock(const SelAv *s) {
    return s->audio && (s->audio->codec_id == AV_CODEC_ID_WMAPRO ||
                        s->audio->codec_id == AV_CODEC_ID_WMALOSSLESS);
}
static int setup_audio(SelAv *s, AVFrame *frame) {
    if (frame->sample_rate < 1 || frame->sample_rate > 192000 ||
        frame->nb_samples < 1 || frame->nb_samples > 65536 ||
        frame->ch_layout.nb_channels < 1 || frame->ch_layout.nb_channels > 8 ||
        !av_channel_layout_check(&frame->ch_layout)) return AVERROR_INVALIDDATA;
    if (s->swr) {
        if (s->audio_rate != frame->sample_rate || s->audio_format != frame->format ||
            av_channel_layout_compare(&frame->ch_layout,&s->channel_layout)) return AVERROR_INVALIDDATA;
        return 0;
    }
    int rc = av_channel_layout_copy(&s->channel_layout,&frame->ch_layout);
    if (rc < 0) return rc;
    AVChannelLayout output = AV_CHANNEL_LAYOUT_STEREO;
    s->audio_rate = frame->sample_rate;
    s->audio_format = frame->format;
    rc = swr_alloc_set_opts2(&s->swr,&output,AV_SAMPLE_FMT_S16,48000,
        &s->channel_layout,(enum AVSampleFormat)frame->format,frame->sample_rate,0,NULL);
    av_channel_layout_uninit(&output);
    if (rc < 0) return rc;
    return swr_init(s->swr);
}
static int audio_unit(SelAv *s, SelAvUnit *unit, AVFrame *f) {
    const AVRational output_rate = {1,48000};
    int input_count = f ? f->nb_samples : 0;
    int rc;
    if (f) {
        rc = setup_audio(s,f);
        if (rc < 0) return rc;
        int64_t pts = f->best_effort_timestamp;
        if (packet_clock(s)) {
            pts = s->packet_anchor;
            s->packet_anchor = AV_NOPTS_VALUE;
        }
        if (pts != AV_NOPTS_VALUE) {
            AVRational tb = s->format->streams[s->ai]->time_base;
            AVRational in_rate = {1,f->sample_rate};
            // Restrict clock arithmetic to an unambiguous, signed media range.
            if (pts < INT64_MIN/4 || pts > INT64_MAX/4) return AVERROR_INVALIDDATA;
            int64_t current = av_rescale_delta(tb,pts,in_rate,input_count,&s->rescale_delta,output_rate);
            int64_t origin = av_rescale_q(s->origin_us,AV_TIME_BASE_Q,output_rate);
            int64_t delay = swr_get_delay(s->swr,48000);
            if (current < INT64_MIN/4 || current > INT64_MAX/4 || origin == INT64_MIN ||
                delay < 0 || delay > 48000) return AVERROR_INVALIDDATA;
            current -= origin+delay;
            // Preserve true timeline gaps. Very small discontinuities can be
            // coarse ASF timestamp rounding or resampler phase rounding.
            if (s->audio_position == AV_NOPTS_VALUE || current > s->audio_position+48 ||
                current < s->audio_position-48) s->audio_position = current;
        } else if (s->audio_position == AV_NOPTS_VALUE) {
            return AVERROR_INVALIDDATA;
        }
    } else if (!s->swr || s->audio_position == AV_NOPTS_VALUE) return 0;
    int capacity = swr_get_out_samples(s->swr,input_count);
    if (capacity < 0) return capacity;
    if (capacity > 65536) return AVERROR_INVALIDDATA;
    if (capacity == 0) capacity = 32;
    av_fast_malloc(&s->samples,&s->samples_cap,(size_t)capacity*4+AV_INPUT_BUFFER_PADDING_SIZE);
    if (!s->samples) return AVERROR(ENOMEM);
    uint8_t *dst[] = { s->samples };
    rc = swr_convert(s->swr,dst,capacity,f ? (const uint8_t**)f->extended_data : NULL,input_count);
    if (rc <= 0) return rc;
    if (s->audio_position > INT64_MAX-rc) return AVERROR_INVALIDDATA;
    unit->pts_us = av_rescale_q(s->audio_position,output_rate,AV_TIME_BASE_Q);
    if (unit->pts_us == INT64_MIN) return AVERROR_INVALIDDATA;
    unit->duration_us = av_rescale_q(rc,output_rate,AV_TIME_BASE_Q);
    unit->bytes = s->samples;
    unit->length = (size_t)rc*4;
    s->audio_position += rc;
    return UNIT_AUDIO;
}
/* If an unusually long sequence of pictures would exceed the compressed
 * reservoir, use a second read position on the same positional mount. It
 * demuxes packets only. Both cursors feed the original decoder and clock.
 * Each audio packet ordinal is submitted once, independent of which read
 * position reached it first. The normal interleaved case opens no cursor. */
int sel_av_audio_cursor(SelAv *s, void *opaque, int (*read_cb)(void*,uint8_t*,int),
                        int64_t (*seek_cb)(void*,int64_t,int)) {
    if (!s || !s->audio || s->cursor) return AVERROR(EINVAL);
    SelAv *cursor = NULL;
    SelAvInfo unused = {0};
    int rc = sel_av_open(opaque,read_cb,seek_cb,ROLE_AUDIO_CURSOR,&unused,&cursor);
    if (rc < 0) return rc;
    AVStream *a = s->format->streams[s->ai];
    AVStream *b = cursor->format->streams[cursor->ai];
    if (s->ai != cursor->ai || a->codecpar->codec_id != b->codecpar->codec_id ||
        av_cmp_q(a->time_base,b->time_base) || a->start_time != b->start_time) {
        sel_av_close(cursor);
        return AVERROR_INVALIDDATA;
    }
    s->cursor = cursor;
    return 0;
}

static int defer_video(SelAv *s) {
    AVPacket *p = s->packet;
    size_t cost = p->buf ? p->buf->size : (size_t)p->size;
    for (int i = 0; i < p->side_data_elems && cost <= SAVED_BYTES; ++i) {
        if (p->side_data[i].size > SAVED_BYTES - cost) return UNIT_INTERLEAVE_LIMIT;
        cost += p->side_data[i].size;
    }
    if (s->queued >= SAVED_PACKETS || cost > SAVED_BYTES - s->deferred_bytes)
        return UNIT_INTERLEAVE_LIMIT;
    unsigned index = (s->first + s->queued) % SAVED_PACKETS;
    if (!s->deferred[index]) s->deferred[index] = av_packet_alloc();
    if (!s->deferred[index]) return AVERROR(ENOMEM);
    av_packet_move_ref(s->deferred[index], p);
    s->costs[index] = cost;
    s->deferred_bytes += cost;
    ++s->queued;
    return 0;
}

int sel_av_next(SelAv *s, SelAvUnit *unit, int audio_only) {
    if (!s || !unit) return AVERROR(EINVAL);
    memset(unit,0,sizeof(*unit));
    if (s->finished) return UNIT_END;
    if (audio_only && !s->audio) return UNIT_AUDIO_END;
    if (audio_only && s->active == s->vi) {
        s->resume_video = 1;
        s->active = -1;
    }
    SelAv *input = (audio_only && s->cursor) ? s->cursor : s;
    /* The extra bound applies only while catching up on already decoded
     * ordinals. Ordinary per-call decode and packet bounds remain unchanged. */
    int step = 0;
    uint64_t skip = 0;
    while (step < 8192) {
        if (input->audio_packets < s->sent_audio && input == s->cursor) {
            if (++skip > 1048576) return AVERROR_INVALIDDATA;
        } else {
            ++step;
        }
        if (!audio_only && s->active < 0 && s->resume_video) {
            s->active = s->vi;
            s->resume_video = 0;
        }
        if (s->active >= 0) {
            int video = s->active == s->vi;
            AVCodecContext *decoder = video ? s->video : s->audio;
            int rc = avcodec_receive_frame(decoder,s->frame);
            if (rc == AVERROR_EOF && !(video ? s->flushed_video : s->flushed_audio))
                return AVERROR_INVALIDDATA;
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
                s->active = -1;
                continue;
            }
            if (rc < 0) return rc;
            rc = video ? video_unit(s,unit) : audio_unit(s,unit,s->frame);
            av_frame_unref(s->frame);
            if (rc != 0) return rc;
            continue;
        }
        if (input->eof && (audio_only || (!s->queued && !s->pending_packet))) {
            int rc;
            if (!audio_only && !s->flushed_video) {
                s->flushed_video = 1;
                rc = avcodec_send_packet(s->video,NULL);
                if (rc < 0 && rc != AVERROR_EOF) return rc;
                s->active = s->vi;
                continue;
            }
            if (s->audio && !s->flushed_audio) {
                s->flushed_audio = 1;
                rc = avcodec_send_packet(s->audio,NULL);
                if (rc < 0 && rc != AVERROR_EOF) return rc;
                s->active = s->ai;
                continue;
            }
            rc = audio_unit(s,unit,NULL);
            if (rc != 0) return rc;
            if (audio_only) return UNIT_AUDIO_END;
            s->finished = 1;
            return UNIT_END;
        }
        int rc;
        AVPacket *p = s->packet;
        if (!audio_only && s->queued) {
            av_packet_move_ref(p, s->deferred[s->first]);
            s->deferred_bytes -= s->costs[s->first];
            --s->queued;
            s->first = (s->first + 1) % SAVED_PACKETS;
        } else if (input == s && s->pending_packet) {
            if (audio_only) return UNIT_INTERLEAVE_LIMIT;
            av_packet_move_ref(p,s->pending_packet);
            av_packet_free(&s->pending_packet);
        } else {
            rc = av_read_frame(input->format,p);
            if (rc == AVERROR_EOF) { input->eof = 1; continue; }
            if (rc < 0) return rc;
        }
        int stream = p->stream_index;
        if (stream != s->ai && (input != s || stream != s->vi)) { av_packet_unref(p); continue; }
        if (p->size < 0 || p->size > 16*1024*1024 || p->flags & AV_PKT_FLAG_CORRUPT) {
            av_packet_unref(p);
            return AVERROR_INVALIDDATA;
        }
        if (stream == s->ai) {
            if (++input->audio_packets <= s->sent_audio) { av_packet_unref(p); continue; }
            if (s->flushed_audio) { av_packet_unref(p); return AVERROR_INVALIDDATA; }
            ++s->sent_audio;
        }
        if (audio_only && stream == s->vi) {
            rc = defer_video(s);
            if (rc < 0) return rc;
            if (rc == UNIT_INTERLEAVE_LIMIT) {
                s->pending_packet = av_packet_alloc();
                if (!s->pending_packet) return AVERROR(ENOMEM);
                av_packet_move_ref(s->pending_packet,p);
                return rc;
            }
            continue;
        }
        if (stream == s->vi && s->video->codec_id == AV_CODEC_ID_THEORA && !p->size) {
            // A zero-length Theora packet repeats the last decoded picture. It
            // must never be passed to the decoder as a flush operation.
            rc = video_time(s,unit,p->pts,p->duration);
            av_packet_unref(p);
            if (rc < 0 || !s->picture_size) return AVERROR_INVALIDDATA;
            unit->bytes = s->picture;
            unit->length = s->picture_size;
            return s->picture_kind;
        }
        if (stream == s->ai && packet_clock(s)) {
            int64_t stamp = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
            if (stamp == AV_NOPTS_VALUE || (s->previous_packet != AV_NOPTS_VALUE && stamp <= s->previous_packet)) {
                av_packet_unref(p);
                return AVERROR_INVALIDDATA;
            }
            if (s->packet_anchor == AV_NOPTS_VALUE) {
                s->packet_anchor = s->delayed_wma && s->previous_packet != AV_NOPTS_VALUE
                    ? s->previous_packet : stamp;
            }
            s->previous_packet = stamp;
        }
        rc = avcodec_send_packet(stream == s->vi ? s->video : s->audio,p);
        av_packet_unref(p);
        if (rc < 0) return rc;
        s->active = stream;
    }
    return AVERROR_INVALIDDATA;
}
