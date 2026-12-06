// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/audio_vorbis.hpp"
#include "audio_encoded_digest.hpp"
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
extern "C" stb_vorbis* selenis_open_bounded_vorbis(const unsigned char*,int,int*,const stb_vorbis_alloc*);
#include <algorithm>
#include <array>
#include <climits>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace selenis {
namespace {
std::uint32_t u32(const unsigned char* bytes) noexcept {
    return std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8)
        | (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
}
std::uint64_t u64(const unsigned char* bytes) noexcept {
    return u32(bytes) | (std::uint64_t(u32(bytes + 4)) << 32);
}
std::uint32_t page_crc(const unsigned char* bytes, std::size_t size) noexcept {
    static const auto table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            auto value = std::uint32_t(i) << 24;
            for (unsigned bit = 0; bit < 8; ++bit)
                value = (value << 1) ^ ((value & 0x80000000u) ? 0x04c11db7u : 0u);
            result[i] = value;
        }
        return result;
    }();
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < size; ++i) {
        const auto byte = i >= 22 && i < 26 ? 0u : bytes[i];
        value = (value << 8) ^ table[(value >> 24) ^ byte];
    }
    return value;
}
// Inspect comment lengths without allocating/reassembling continued packets.
// The unchanged codec stores these uint32 fields in signed allocation sizes.
class CommentBounds {
public:
    explicit CommentBounds(std::size_t workspace) : workspace_(workspace) {}
    void consume(std::string_view bytes) {
        while (!bytes.empty()) {
            if (phase_ == Phase::done) return; // Legal padding after the framing bit.
            if (phase_ == Phase::vendor || phase_ == Phase::body) {
                const auto skip = std::min<std::size_t>(remaining_, bytes.size());
                bytes.remove_prefix(skip);
                remaining_ -= static_cast<std::uint32_t>(skip);
                if (remaining_) return;
                phase_ = phase_ == Phase::vendor ? Phase::count
                    : (--comments_ ? Phase::length : Phase::framing);
                continue;
            }
            if (phase_ == Phase::framing) {
                if (!(static_cast<unsigned char>(bytes.front()) & 1u))
                    throw std::invalid_argument("OGG Vorbis comment framing bit is absent");
                phase_ = Phase::done;
                continue;
            }
            value_ |= std::uint32_t(static_cast<unsigned char>(bytes.front())) << (8 * word_bytes_++);
            bytes.remove_prefix(1);
            if (word_bytes_ != 4) continue;
            const auto value = value_;
            value_ = 0;
            word_bytes_ = 0;
            if (value >= static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
                throw std::invalid_argument("OGG Vorbis comment length/count exceeds signed codec extent");
            if (phase_ == Phase::count) {
                if (value > workspace_ / sizeof(char*))
                    throw std::length_error("OGG Vorbis comment list exceeds decoder workspace");
                comments_ = value;
                phase_ = value ? Phase::length : Phase::framing;
            } else {
                if (static_cast<std::size_t>(value) >= workspace_)
                    throw std::length_error("OGG Vorbis comment string exceeds decoder workspace");
                remaining_ = value;
                if (phase_ == Phase::vendor_length)
                    phase_ = value ? Phase::vendor : Phase::count;
                else phase_ = value ? Phase::body
                    : (--comments_ ? Phase::length : Phase::framing);
            }
        }
    }
    void finish() const {
        if (phase_ != Phase::done)
            throw std::invalid_argument("OGG Vorbis comment lengths exceed the actual packet");
    }
private:
    enum class Phase { vendor_length, vendor, count, length, body, framing, done };
    const std::size_t workspace_;
    Phase phase_ = Phase::vendor_length;
    std::uint32_t value_ = 0, remaining_ = 0, comments_ = 0;
    unsigned word_bytes_ = 0;
};
class SetupBits {
public:
    explicit SetupBits(const std::vector<unsigned char>& bytes) : bytes_(bytes) {}
    std::uint32_t read(unsigned count) {
        if (count > 32 || count > bytes_.size() * 8 - position_)
            throw std::invalid_argument("OGG Vorbis setup codebook is truncated");
        std::uint32_t value = 0;
        for (unsigned bit = 0; bit < count; ++bit, ++position_)
            value |= std::uint32_t((bytes_[position_ / 8] >> (position_ % 8)) & 1u) << bit;
        return value;
    }
    void skip(std::uint64_t count) {
        if (count > bytes_.size() * 8 - position_)
            throw std::invalid_argument("OGG Vorbis lookup values exceed the actual packet");
        position_ += static_cast<std::size_t>(count);
    }
private:
    const std::vector<unsigned char>& bytes_;
    std::size_t position_ = 0;
};
unsigned bit_width(std::uint32_t value) noexcept {
    unsigned count = 0;
    for (; value; value >>= 1) ++count;
    return count;
}
std::uint32_t lookup1_count(std::uint32_t entries, std::uint32_t dimensions) {
    std::uint32_t low = 1, high = entries + 1;
    while (high - low > 1) {
        const auto candidate = low + (high - low) / 2;
        std::uint32_t power = 1;
        bool fits = true;
        for (std::uint32_t i = 0; i < dimensions; ++i) {
            if (power > entries / candidate) { fits = false; break; }
            power *= candidate;
        }
        if (fits) low = candidate;
        else high = candidate;
    }
    // Bound the codec's floating power-to-int probes, including one cell of
    // rounding headroom. This intentionally restricts high-dimensional books.
    std::uint32_t power = 1;
    const auto probe = low + 2;
    for (std::uint32_t i = 0; i < dimensions; ++i) {
        if (power > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) / probe)
            throw std::length_error("OGG Vorbis lookup1 exceeds supported signed power extent");
        power *= probe;
    }
    return low;
}
// Bounds-only inspection of setup codebooks. Floor/residue/mapping and actual
// sample synthesis stay in the codec. Products cannot narrow to signed sizes.
void check_setup_codebooks(const std::vector<unsigned char>& bytes, std::size_t workspace) {
    SetupBits bits(bytes);
    bits.skip(7 * 8);
    const auto books = bits.read(8) + 1;
    for (std::uint32_t book = 0; book < books; ++book) {
        if (bits.read(24) != 0x564342u)
            throw std::invalid_argument("OGG Vorbis codebook sync is invalid");
        const auto dimensions = bits.read(16), entries = bits.read(24);
        if (!dimensions || !entries)
            throw std::invalid_argument("OGG Vorbis codebook requires nonzero dimensions and entries");
        if (dimensions > 64 || std::uint64_t(dimensions) * entries > workspace / sizeof(float))
            throw std::length_error("OGG Vorbis codebook exceeds the supported setup workspace");
        if (bits.read(1)) {
            auto length = bits.read(5) + 1;
            std::uint32_t remaining = entries;
            while (remaining) {
                if (length > 32)
                    throw std::invalid_argument("OGG Vorbis ordered codeword length exceeds 32 bits");
                const auto count = bits.read(bit_width(remaining));
                if (count > remaining)
                    throw std::invalid_argument("OGG Vorbis ordered codeword count exceeds entries");
                remaining -= count;
                ++length;
            }
        } else {
            const auto sparse = bits.read(1);
            for (std::uint32_t entry = 0; entry < entries; ++entry)
                if (!sparse || bits.read(1)) bits.skip(5);
        }
        const auto lookup = bits.read(4);
        if (lookup > 2) throw std::invalid_argument("OGG Vorbis lookup type is unsupported");
        if (lookup) {
            bits.skip(64);
            const auto value_bits = bits.read(4) + 1;
            bits.skip(1);
            const auto values = lookup == 1 ? lookup1_count(entries, dimensions)
                : std::uint64_t(entries) * dimensions;
            bits.skip(values * value_bits);
        }
    }
}
struct VorbisExtent {
    std::size_t frames;
    bool has_eos;
};

// Validate the entire owned extent before invoking a codec which can recover
// sync. Some files end on a complete page without setting the EOS bit.
VorbisExtent intact_stream_extent(std::string_view bytes, const AudioDecodeLimits& limits) {
    const auto* input = reinterpret_cast<const unsigned char*>(bytes.data());
    std::size_t offset = 0;
    std::size_t packets = 0, packet_bytes = 0;
    std::array<unsigned char, 7> prefix{};
    CommentBounds comment(limits.maximum_decoder_bytes);
    std::vector<unsigned char> setup;
    std::uint32_t serial = 0, sequence = 0;
    bool first = true, continuation = false;
    std::uint64_t previous_granule = 0;
    bool ordered_granules = true;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto* page = input + offset;
        if (remaining < 27 || std::string_view(reinterpret_cast<const char*>(page), 4) != "OggS"
            || page[4] != 0 || (page[5] & ~7u))
            throw std::invalid_argument("OGG requires intact version-0 page headers");
        const auto flags = page[5];
        if (first) {
            if (!(flags & 2u) || (flags & 1u) || u32(page + 18) != 0)
                throw std::invalid_argument("OGG requires an initial uncontinued BOS page");
            serial = u32(page + 14);
        } else if ((flags & 2u) || u32(page + 14) != serial
                   || u32(page + 18) != sequence || bool(flags & 1u) != continuation) {
            throw std::invalid_argument("OGG requires one contiguous logical stream");
        }
        const std::size_t segments = page[26], header = 27 + segments;
        if (!segments || header > remaining)
            throw std::invalid_argument("OGG segment table is absent or truncated");
        std::size_t payload = 0;
        for (std::size_t i = 0; i < segments; ++i) payload += page[27 + i];
        if (payload > remaining - header)
            throw std::invalid_argument("OGG page payload is truncated");
        const auto extent = header + payload;
        if (page_crc(page, extent) != u32(page + 22))
            throw std::invalid_argument("OGG page checksum mismatch");
        std::size_t body = header;
        for (std::size_t i = 0; i < segments; ++i) {
            const std::size_t length = page[27 + i];
            if (packets < 3) {
                const auto prefix_bytes = std::min<std::size_t>(length,
                    packet_bytes < prefix.size() ? prefix.size() - packet_bytes : 0);
                for (std::size_t j = 0; j < prefix_bytes; ++j)
                    prefix[packet_bytes + j] = page[body + j];
                if (packets == 1 && length > prefix_bytes)
                    comment.consume(std::string_view(reinterpret_cast<const char*>(page + body + prefix_bytes),
                                                     length - prefix_bytes));
                if (packets == 2) {
                    if (length > limits.maximum_decoder_bytes - setup.size())
                        throw std::length_error("OGG Vorbis setup preflight packet exceeds its byte budget");
                    if (setup.capacity() == 0) {
                        setup.reserve(std::min(bytes.size(), limits.maximum_decoder_bytes));
                        if (setup.capacity() > limits.maximum_decoder_bytes)
                            throw std::length_error("OGG setup allocated capacity exceeds decoder workspace");
                    }
                    setup.insert(setup.end(), page + body, page + body + length);
                }
            }
            packet_bytes += length;
            body += length;
            if (length < 255) {
                if (!packet_bytes)
                    throw std::invalid_argument("OGG empty packets are outside this decode subset");
                if (packets < 3) {
                    const auto type = static_cast<unsigned char>(1 + 2 * packets);
                    if (packet_bytes < prefix.size() || prefix[0] != type
                        || std::string_view(reinterpret_cast<const char*>(prefix.data() + 1), 6) != "vorbis")
                        throw std::invalid_argument("OGG requires ordered Vorbis identification/comment/setup headers");
                    if (packets == 1) comment.finish();
                    if (packets == 2) check_setup_codebooks(setup, limits.maximum_decoder_bytes);
                }
                ++packets;
                packet_bytes = 0;
            }
        }
        continuation = page[header - 1] == 255;
        offset += extent;
        const bool eos = (flags & 4u) != 0;
        const auto frames = u64(page + 6);
        constexpr auto unknown_granule = std::numeric_limits<std::uint64_t>::max();
        if (frames != unknown_granule) {
            ordered_granules &= frames >= previous_granule;
            previous_granule = frames;
        }
        if (eos || offset == bytes.size()) {
            if (offset != bytes.size() || continuation || packets <= 3)
                throw std::invalid_argument("OGG requires a complete packet at the end of the stream");
            if (!frames || frames == unknown_granule || (!eos && !ordered_granules))
                throw std::invalid_argument("OGG contains no declared complete PCM frames");
            if (frames > limits.maximum_frames
                || frames > std::numeric_limits<std::uint32_t>::max()
                || frames > std::numeric_limits<std::size_t>::max())
                throw std::length_error("OGG frame limit exceeded");
            return {static_cast<std::size_t>(frames), eos};
        }
        first = false;
        ++sequence;
    }
    throw std::invalid_argument("OGG contains no audio pages");
}
struct VorbisCloser {
    void operator()(stb_vorbis* decoder) const noexcept { stb_vorbis_close(decoder); }
};

// A granule is a sample position. At a clean EOS it can be slightly ahead
// of the number of samples delivered, due to the initial overlap or a page
// boundary's sample position. Require the codec to reach the declared position
// at physical EOF and bound this compatibility case to one decoder frame.
bool complete_short_pcm(stb_vorbis* decoder, VorbisExtent extent, std::size_t encoded_bytes,
                        std::size_t produced) noexcept {
    if (!extent.has_eos || !produced || produced >= extent.frames
        || stb_vorbis_get_file_offset(decoder) != encoded_bytes) return false;
    const auto position = stb_vorbis_get_sample_offset(decoder);
    const auto frame_size = stb_vorbis_get_info(decoder).max_frame_size;
    return position >= 0 && static_cast<std::size_t>(position) >= extent.frames
        && frame_size > 0 && extent.frames - produced <= static_cast<std::size_t>(frame_size);
}

constexpr std::size_t eager_clip_frames = 256 * 1024;

class VorbisWindow final : public WindowedPcm {
    static constexpr std::size_t page_frames = 1024;
    std::shared_ptr<const std::string> encoded_;
    const std::shared_ptr<const AudioEncodedDigest> identity_;
    const AudioDecodeLimits limits_;
    std::vector<std::max_align_t> arena_;
    std::unique_ptr<stb_vorbis, VorbisCloser> decoder_;
    std::size_t native_frames_, frames_;
    unsigned native_rate_, output_rate_, native_channels_;
    mutable std::mutex lock_;
    mutable std::size_t next_ = 0;
    mutable std::array<std::size_t,2> pages_{SIZE_MAX,SIZE_MAX};
    mutable std::array<std::array<std::int16_t,page_frames*2>,2> samples_{};

    void decode(std::int16_t* buffer, std::size_t frames) const {
        const auto got = stb_vorbis_get_samples_short_interleaved(decoder_.get(), native_channels_,
            buffer, static_cast<int>(frames * native_channels_));
        if (got != static_cast<int>(frames) || stb_vorbis_get_error(decoder_.get()) != VORBIS__no_error)
            throw std::invalid_argument("incomplete OGG playback window");
        next_ += frames;
        // The checked EOS granule trims the logical stream, including when
        // later packets on the same final page can still synthesize samples.
    }
    std::int16_t sample(std::size_t element) const {
        const auto width = page_frames * native_channels_;
        const auto page = element / width, slot = page % pages_.size();
        if (pages_[slot] != page) {
            const auto start = page * page_frames;
            if (start != next_) {
                // stb_vorbis_seek calls seek_frame and consumes the intra-frame
                // offset. Never decode a missing prefix from sample zero.
                const auto ok=start ? stb_vorbis_seek(decoder_.get(),static_cast<unsigned>(start))
                                    : stb_vorbis_seek_start(decoder_.get());
                if (!ok) throw std::invalid_argument("OGG playback seek failed");
                next_=start;
            }
            auto* buffer = samples_[slot].data();
            decode(buffer,std::min(page_frames,native_frames_-start));
            pages_[slot] = page;
        }
        return samples_[slot][element % width];
    }
public:
    VorbisWindow(std::shared_ptr<const std::string> bytes, std::shared_ptr<const AudioEncodedDigest> identity,
                 std::size_t frames, unsigned rate, const AudioDecodeLimits& limits)
        : encoded_(std::move(bytes)),identity_(std::move(identity)),limits_(limits),
          native_frames_(frames), output_rate_(rate) {
        const auto max_units = limits.maximum_decoder_bytes / sizeof(std::max_align_t);
        if (!max_units || max_units > std::size_t(INT_MAX/2)/sizeof(std::max_align_t))
            throw std::length_error("OGG decoder workspace exceeds supported extent");
        for (auto units = std::min(max_units,65536/sizeof(std::max_align_t));;) {
            arena_ = std::vector<std::max_align_t>(units);
            stb_vorbis_alloc arena{reinterpret_cast<char*>(arena_.data()),static_cast<int>(units*sizeof(std::max_align_t))};
            int error=0;
            decoder_.reset(selenis_open_bounded_vorbis(reinterpret_cast<const unsigned char*>(encoded_->data()),
                static_cast<int>(encoded_->size()),&error,&arena));
            if (decoder_) break;
            if (error != VORBIS_outofmem) throw std::invalid_argument("invalid OGG playback headers");
            if (units == max_units) throw std::length_error("OGG decoder workspace exhausted");
            std::vector<std::max_align_t>().swap(arena_);
            units=std::min(units*2,max_units);
        }
        const auto info=stb_vorbis_get_info(decoder_.get());
        if ((info.channels!=1 && info.channels!=2) || !info.sample_rate || info.sample_rate>192000
            || !rate || rate>192000) throw std::invalid_argument("invalid Vorbis playback format");
        if (stb_vorbis_stream_length_in_samples(decoder_.get())!=frames
            || stb_vorbis_get_error(decoder_.get())!=VORBIS__no_error)
            throw std::invalid_argument("OGG declared length differs from the Vorbis decoder");
        native_rate_=info.sample_rate;native_channels_=static_cast<unsigned>(info.channels);
        const auto out=(std::uint64_t(frames)*rate+native_rate_-1)/native_rate_;
        if (!out || out>limits.maximum_frames || out>SIZE_MAX
            || sizeof(samples_)>limits.maximum_pcm_bytes || sizeof(samples_)>limits.maximum_conversion_bytes)
            throw std::length_error("Vorbis playback window or frame budget exceeded");
        frames_=static_cast<std::size_t>(out);
    }
    std::uint16_t channels() const noexcept override {return static_cast<std::uint16_t>(native_channels_);}
    std::uint32_t sample_rate() const noexcept override {return output_rate_;}
    std::size_t frames() const noexcept override {return frames_;}
    AudioStorage storage() const noexcept override {
        return {sizeof(samples_),encoded_->capacity()+1,arena_.capacity()*sizeof(std::max_align_t)};
    }
    std::string identity_key() const override {
        return "vorbis-v2:" + identity_->sha1() + ":" + std::to_string(output_rate_);
    }
    std::shared_ptr<const WindowedPcm> independent() const override {
        return std::make_shared<VorbisWindow>(encoded_,identity_,native_frames_,output_rate_,limits_);
    }
    std::optional<PcmSound> read_short_eos_clip(VorbisExtent extent) {
        // A short stream that is forced into the windowed API (a loop or
        // continuation) must use the same length as ordinary playback. Probe
        // without storing PCM, keeping ordinary compressed windows intact.
        std::size_t produced = 0;
        bool use_owned_pcm = false;
        while (produced < extent.frames) {
            float** samples = nullptr;
            const auto count = stb_vorbis_get_frame_float(decoder_.get(), nullptr, &samples);
            if (stb_vorbis_get_error(decoder_.get()) != VORBIS__no_error) break;
            if (count <= 0) {
                use_owned_pcm = count == 0 && complete_short_pcm(decoder_.get(), extent, encoded_->size(), produced);
                break;
            }
            produced += static_cast<std::size_t>(count);
        }
        if (!stb_vorbis_seek_start(decoder_.get()) || stb_vorbis_get_error(decoder_.get()) != VORBIS__no_error)
            throw std::invalid_argument("OGG playback rewind failed");
        if (!use_owned_pcm) return std::nullopt;

        PcmSound pcm;
        pcm.channels = static_cast<std::uint16_t>(native_channels_);
        pcm.sample_rate = native_rate_;
        const auto samples = produced * native_channels_;
        if (samples > limits_.maximum_pcm_bytes / sizeof(std::int16_t))
            throw std::length_error("OGG decoded PCM byte limit exceeded");
        pcm.samples.resize(samples);
        if (pcm.samples.capacity() > limits_.maximum_pcm_bytes / sizeof(std::int16_t))
            throw std::length_error("OGG allocated PCM capacity exceeds storage budget");
        decode(pcm.samples.data(), produced);
        return pcm;
    }
    void read(std::size_t first,std::size_t count,std::int16_t* out) const override {
        if (first>frames_ || count>frames_-first) throw std::out_of_range("Vorbis playback frame range");
        std::lock_guard<std::mutex> guard(lock_);
        for (auto frame=first;frame<first+count;++frame) {
            const auto phase=std::uint64_t(frame)*native_rate_;
            const auto current=static_cast<std::size_t>(phase/output_rate_);
            const auto fraction=static_cast<std::int64_t>(phase%output_rate_);
            for (unsigned c=0;c<native_channels_;++c) {
                const auto a=sample(current*native_channels_+c);
                if (!fraction) { *out++=a;continue; }
                const auto b=sample(std::min(current+1,native_frames_-1)*native_channels_+c);
                const auto v=std::int64_t(a)*(output_rate_-fraction)+std::int64_t(b)*fraction;
                const auto half=output_rate_/2;
                *out++=static_cast<std::int16_t>(v<0 ? -((-v+half)/output_rate_) : (v+half)/output_rate_);
            }
        }
    }
};

class OwnedVorbisClip final : public WindowedPcm {
    std::shared_ptr<const PcmSound> pcm_;
    std::shared_ptr<const AudioEncodedDigest> identity_;
public:
    OwnedVorbisClip(PcmSound pcm, std::shared_ptr<const AudioEncodedDigest> identity)
        : pcm_(std::make_shared<const PcmSound>(std::move(pcm))), identity_(std::move(identity)) {}
    std::uint16_t channels() const noexcept override { return pcm_->channels; }
    std::uint32_t sample_rate() const noexcept override { return pcm_->sample_rate; }
    std::size_t frames() const noexcept override { return pcm_->frames(); }
    AudioStorage storage() const noexcept override { return pcm_->storage(); }
    std::string identity_key() const override {
        return "vorbis-v2:" + identity_->sha1() + ":" + std::to_string(sample_rate());
    }
    std::shared_ptr<const WindowedPcm> independent() const override {
        return std::make_shared<OwnedVorbisClip>(*this);
    }
    void read(std::size_t first, std::size_t count, std::int16_t* output) const override {
        if (first > frames() || count > frames() - first)
            throw std::out_of_range("Vorbis clip frame range");
        std::copy_n(pcm_->samples.data() + first * channels(), count * channels(), output);
    }
};

class VorbisPair final : public WindowedPcm {
    std::shared_ptr<const WindowedPcm> a_,b_;
    std::uint16_t channels_;
    std::uint32_t rate_;
    void read_part(const WindowedPcm& part,std::size_t pos,std::size_t count,std::int16_t* out) const {
        part.read(pos,count,out);
        if (part.channels()!=channels_) for (auto n=count;n>0;--n) {
            const auto mono=out[n-1];out[2*n-2]=mono;out[2*n-1]=mono;
        }
    }
public:
    VorbisPair(std::shared_ptr<const WindowedPcm> a,std::shared_ptr<const WindowedPcm> b):
        a_(std::move(a)),b_(std::move(b)),channels_(std::max(a_->channels(),b_->channels())),rate_(a_->sample_rate()) {}
    std::string identity_key() const override {return a_->identity_key()+"|"+b_->identity_key();}
    std::shared_ptr<const WindowedPcm> independent() const override {
        return std::make_shared<VorbisPair>(a_->independent(),b_->independent());
    }
    std::size_t frames() const noexcept override { return a_->frames()+b_->frames(); }
    std::uint16_t channels() const noexcept override {return channels_;}
    std::uint32_t sample_rate() const noexcept override {return rate_;}
    AudioStorage storage() const noexcept override {
        const auto a=a_->storage(),b=b_->storage();return {a.pcm+b.pcm,a.encoded+b.encoded,a.decoder+b.decoder};
    }
    void read(std::size_t pos,std::size_t count,std::int16_t* out) const override {
        if (pos>frames() || count>frames()-pos) throw std::out_of_range("Vorbis pair frame range");
        if (pos<a_->frames()) {
            const auto n=std::min(count,a_->frames()-pos);read_part(*a_,pos,n,out);
            pos+=n;out+=n*channels_;count-=n;
        }
        if (count) read_part(*b_,pos-a_->frames(),count,out);
    }
};
}

bool detail::prepare_vorbis_playback(std::string& bytes, bool force, std::uint32_t output_rate,
    const AudioDecodeLimits& limits, PcmSound& pcm, std::shared_ptr<AudioEncodedDigest> identity) {
    if (bytes.size()>limits.maximum_encoded_bytes || bytes.size()>INT_MAX)
        throw std::length_error("OGG encoded byte limit exceeded");
    const auto extent = intact_stream_extent(bytes, limits);
    // Short non-looping voices/effects keep the cheaper flat PCM path.
    if (!force && extent.frames <= eager_clip_frames) return false;
    if (!identity) identity = std::make_shared<AudioEncodedDigest>();
    auto encoded = std::make_shared<const std::string>(std::move(bytes));
    identity->remember(encoded);
    auto reader = std::make_shared<VorbisWindow>(std::move(encoded), identity, extent.frames, output_rate, limits);
    std::shared_ptr<const WindowedPcm> playback;
    if (extent.has_eos && extent.frames <= eager_clip_frames) {
        if (auto owned = reader->read_short_eos_clip(extent)) {
            reader.reset();
            auto conversion = limits;
            conversion.maximum_conversion_bytes = std::min(limits.maximum_conversion_bytes, limits.maximum_pcm_bytes);
            auto converted = convert_pcm16_for_output(std::move(*owned), output_rate, conversion);
            converted.encoded_source = identity->owned_bytes();
            playback = std::make_shared<OwnedVorbisClip>(std::move(converted), std::move(identity));
        }
    }
    if (!playback) playback = std::move(reader);
    pcm.sample_rate = output_rate;
    pcm.channels = playback->channels();
    pcm.windowed = std::move(playback);
    return true;
}
bool prepare_vorbis_playback(std::string& bytes, bool force, std::uint32_t output_rate,
    const AudioDecodeLimits& limits, PcmSound& pcm) {
    return detail::prepare_vorbis_playback(bytes, force, output_rate, limits, pcm, {});
}

PcmSound join_vorbis_playback(PcmSound first,PcmSound second) {
    if (!first.windowed || !second.windowed || !first.valid_window() || !second.valid_window()
        || first.sample_rate!=second.sample_rate)
        throw std::invalid_argument("incompatible Vorbis playback continuation");
    PcmSound result;result.sample_rate=first.sample_rate;result.channels=std::max(first.channels,second.channels);
    result.loop_start_frame=first.frames();
    result.windowed=std::make_shared<VorbisPair>(std::move(first.windowed),std::move(second.windowed));return result;
}

PcmSound decode_ogg_vorbis_pcm16(std::string_view bytes, AudioDecodeLimits limits) {
    static_assert(sizeof(short) == sizeof(std::int16_t));
    if (!limits.maximum_encoded_bytes || !limits.maximum_frames || !limits.maximum_pcm_bytes
        || !limits.maximum_decoder_bytes)
        throw std::invalid_argument("audio decode limits must be positive");
    if (bytes.size() > limits.maximum_encoded_bytes
        || bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::length_error("OGG encoded byte limit exceeded");
    // The codec uses signed sizes when adding a setup allocation to its offset.
    if (limits.maximum_decoder_bytes > static_cast<std::size_t>(std::numeric_limits<int>::max() / 2))
        throw std::length_error("OGG decoder workspace exceeds supported extent");
    const auto extent = intact_stream_extent(bytes, limits);
    const auto frames = extent.frames;
    const auto elements = limits.maximum_decoder_bytes / sizeof(std::max_align_t);
    if (!elements) throw std::length_error("OGG decoder workspace is too small");
    auto workspace = std::make_unique<std::max_align_t[]>(elements);
    const stb_vorbis_alloc allocation{reinterpret_cast<char*>(workspace.get()),
        static_cast<int>(elements * sizeof(std::max_align_t))};
    int error = 0;
    std::unique_ptr<stb_vorbis, VorbisCloser> decoder(selenis_open_bounded_vorbis(
        reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()),
        &error, &allocation));
    if (!decoder) {
        if (error == VORBIS_outofmem) throw std::length_error("OGG decoder workspace exhausted");
        throw std::invalid_argument("invalid or unsupported OGG Vorbis headers");
    }
    const auto info = stb_vorbis_get_info(decoder.get());
    if ((info.channels != 1 && info.channels != 2) || !info.sample_rate || info.sample_rate > 192000)
        throw std::invalid_argument("OGG requires mono/stereo Vorbis at sample rate 1..192000");
    if (frames > std::numeric_limits<std::size_t>::max() / static_cast<unsigned>(info.channels))
        throw std::length_error("OGG sample count overflow");
    const auto samples = frames * static_cast<unsigned>(info.channels);
    if (samples > limits.maximum_pcm_bytes / sizeof(std::int16_t)
        || samples > std::vector<std::int16_t>().max_size())
        throw std::length_error("OGG decoded PCM byte limit exceeded");
    if (stb_vorbis_stream_length_in_samples(decoder.get()) != frames
        || stb_vorbis_get_error(decoder.get()) != VORBIS__no_error)
        throw std::invalid_argument("OGG declared length differs from the Vorbis decoder");
    PcmSound result;
    result.channels = static_cast<std::uint16_t>(info.channels);
    result.sample_rate = info.sample_rate;
    result.samples.resize(samples);
    if (result.samples.capacity() > limits.maximum_pcm_bytes / sizeof(std::int16_t))
        throw std::length_error("OGG allocated PCM capacity exceeds storage budget");
    std::size_t consumed = 0;
    while (consumed < frames) {
        const auto requested = std::min<std::size_t>(frames - consumed, 4096);
        const auto count = stb_vorbis_get_samples_short_interleaved(decoder.get(), info.channels,
            result.samples.data() + consumed * result.channels,
            static_cast<int>(requested * result.channels));
        if (count < 0 || static_cast<std::size_t>(count) > requested
            || stb_vorbis_get_error(decoder.get()) != VORBIS__no_error)
            throw std::invalid_argument("incomplete OGG decode");
        consumed += static_cast<std::size_t>(count);
        if (static_cast<std::size_t>(count) < requested) {
            if (!complete_short_pcm(decoder.get(), extent, bytes.size(), consumed))
                throw std::invalid_argument("incomplete OGG decode");
            result.samples.resize(consumed * result.channels);
            break;
        }
    }
    // Keep the checked PCM length. No extra read is needed to collect padding.
    return result;
}
}
