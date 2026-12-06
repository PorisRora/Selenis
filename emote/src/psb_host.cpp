// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/psb_host.hpp"
#include "serica_api.hpp"
#include "serica_producer.hpp"
#include "serica/emote_player.hpp"
#include "serica/psb_frame_renderer.hpp"
#include "serica/psb_model.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <istream>
#include <iterator>
#include <streambuf>
#include <stdexcept>
#include "sha1.hpp"

#ifdef SELENIS_VIDEO_FFMPEG
extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}
#endif

namespace selenis {
namespace {

class ReadOnlyArchiveBuffer final : public std::streambuf {
public:
    explicit ReadOnlyArchiveBuffer(const std::vector<std::uint8_t>& bytes) {
        // The get area only reads the archive. The streambuf API uses char*
        // for its cursors even when no write area is installed.
        auto* begin = bytes.empty() ? &empty_
            : const_cast<char*>(reinterpret_cast<const char*>(bytes.data()));
        setg(begin, begin, begin + bytes.size());
    }

private:
    char empty_ = 0;
};

std::string archive_sha1(const std::vector<std::uint8_t>& bytes) {
#ifdef SELENIS_VIDEO_FFMPEG
    // Reuse the selected libavutil when the host already links media support.
    std::unique_ptr<AVSHA, decltype(&av_free)> state(av_sha_alloc(), av_free);
    if (state && av_sha_init(state.get(), 160) == 0) {
        std::array<std::uint8_t, 20> digest{};
        if (!bytes.empty()) av_sha_update(state.get(), bytes.data(), bytes.size());
        av_sha_final(state.get(), digest.data());
        constexpr char hex[] = "0123456789abcdef";
        std::string result(digest.size() * 2, '0');
        for (std::size_t i = 0; i < digest.size(); ++i) {
            result[2 * i] = hex[digest[i] >> 4];
            result[2 * i + 1] = hex[digest[i] & 15];
        }
        return result;
    }
#endif
    SHA1 hash;
    ReadOnlyArchiveBuffer buffer(bytes);
    std::istream stream(&buffer);
    hash.update(stream);
    return hash.final();
}

class ReadOnlyArchiveStream final : public std::streambuf {
public:
    explicit ReadOnlyArchiveStream(ResourceStream& source) : source_(source) {}
private:
    int_type underflow() override {
        if (position_ == source_.size()) return traits_type::eof();
        const auto requested = static_cast<std::size_t>(std::min<std::uint64_t>(
            source_.size() - position_, std::min(buffer_.size(), source_.max_read_bytes())));
        const auto read = source_.read_at(position_, buffer_.data(), requested);
        if (read != requested) throw std::runtime_error("incomplete E-mote digest stream");
        position_ += read;
        setg(buffer_.data(), buffer_.data(), buffer_.data() + read);
        return traits_type::to_int_type(*gptr());
    }
    ResourceStream& source_;
    std::uint64_t position_ = 0;
    std::array<char, 16 * 1024> buffer_{};
};

} // namespace

struct PsbEmoteBackend::ArchiveDigest {
    std::unique_ptr<ResourceStream> immutable_bytes;
    std::vector<std::uint8_t> encoded;
    std::string digest;

    const std::string& get() {
        if (!digest.empty()) return digest;
        if (immutable_bytes) {
            ReadOnlyArchiveStream buffer(*immutable_bytes);
            std::istream stream(&buffer);
            stream.exceptions(std::ios::badbit);
            SHA1 hash;
            hash.update(stream);
            digest = hash.final();
            immutable_bytes.reset();
        } else {
            digest = archive_sha1(encoded);
        }
        return digest;
    }
};

std::pair<unsigned, unsigned> psb_canvas_size(const EmoteLayerRequest& request, const serica::EmotePlayer& player) {
    if (request.width < 0 || request.height < 0)
        throw std::invalid_argument("negative E-mote canvas size");
    double width = request.width, height = request.height;
    if (!request.width || !request.height) {
        // The profile rectangle starts empty. Setting either endpoint computes
        // its inclusive extent. An axis with no authored endpoint stays empty.
        float left = 0, top = 0, right = 0, bottom = 0;
        bool horizontal = false, vertical = false;
        const auto count = player.countCharaProfiles();
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto name = player.getCharaProfileLabelAt(i);
            if (!name) continue;
            if (*name == "boundsLeft") { left = player.getCharaProfile("boundsLeft"); horizontal = true; }
            else if (*name == "boundsRight") { right = player.getCharaProfile("boundsRight"); horizontal = true; }
            else if (*name == "boundsTop") { top = player.getCharaProfile("boundsTop"); vertical = true; }
            else if (*name == "boundsBottom") { bottom = player.getCharaProfile("boundsBottom"); vertical = true; }
        }
        const float w = horizontal ? (right - left) + 1.f : 0.f;
        const float h = vertical ? (bottom - top) + 1.f : 0.f;
        if (w > 0 && h > 0) {
            width = std::ceil(w);
            height = std::ceil(h);
        } else {
            width = request.renderer_size.first;
            height = request.renderer_size.second;
        }
    }
    if (width == 0 || height == 0)
        throw std::invalid_argument("E-mote canvas fallback requires renderer dimensions");
    if (width > 8192 || height > 8192)
        throw std::length_error("E-mote output axis exceeds the CPU producer limit");
    return {static_cast<unsigned>(width), static_cast<unsigned>(height)};
}

void PsbEmoteBackend::remember(std::vector<Resident>::iterator entry,
                               const std::shared_ptr<const serica::PsbModel>& model) {
    constexpr std::size_t warm_byte_limit = 128u << 20;
    constexpr std::size_t warm_model_limit = 4;
    if (entry->byte_charge + model->archive_structure_bytes > warm_byte_limit) return;
    entry->warm_model = model;
    std::rotate(entry, std::next(entry), residents_.end());
    std::size_t remaining_bytes = warm_byte_limit;
    std::size_t remaining_models = warm_model_limit;
    for (auto recent = residents_.rbegin(); recent != residents_.rend(); ++recent) {
        if (!recent->warm_model) continue;
        const auto bytes = recent->byte_charge + recent->warm_model->archive_structure_bytes;
        if (!remaining_models || bytes > remaining_bytes) {
            recent->warm_model.reset();
        } else {
            remaining_bytes -= bytes;
            --remaining_models;
        }
    }
    residents_.erase(std::remove_if(residents_.begin(), residents_.end(), [](const Resident& candidate) {
        return candidate.model.expired();
    }), residents_.end());
}

std::pair<std::shared_ptr<const serica::PsbModel>, std::shared_ptr<PsbEmoteBackend::ArchiveDigest>>
PsbEmoteBackend::load_archive(
        const Resources& resources, std::string_view key, serica::PsbArchiveRole role, bool retain_bc3) {
    constexpr std::size_t file_limit = 128u << 20;
    constexpr std::size_t resident_byte_limit = 512u << 20;
    constexpr std::size_t resident_model_limit = 32;
    residents_.erase(std::remove_if(residents_.begin(), residents_.end(), [](const Resident& entry) {
        return entry.model.expired();
    }), residents_.end());
    const auto identity = resources.immutable_identity(key);
    const auto compatible = [=](const Resident& entry) {
        return role == entry.role && retain_bc3 == entry.retains_bc3;
    };
    auto match = residents_.end();
    if (identity) {
        match = std::find_if(residents_.begin(), residents_.end(), [&](const Resident& entry) {
            return compatible(entry) && entry.identity && entry.identity->owner == identity->owner
                && entry.identity->key == identity->key;
        });
    }
    std::shared_ptr<const serica::PsbModel> model;
    if (match != residents_.end()) model = match->model.lock();
    std::vector<std::uint8_t> bytes;
    std::unique_ptr<ResourceStream> stream;
    if (!model) {
        ResourceStreamLimits limits;
        limits.max_file_bytes = file_limit;
        limits.max_read_bytes = file_limit;
        limits.max_buffer_bytes = file_limit;
        stream = resources.open(key, limits);
        if (!stream) return {};
        if (stream->size() > file_limit)
            throw std::length_error("E-mote model input byte budget exceeded");
        bytes.resize(static_cast<std::size_t>(stream->size()));
        for (std::size_t pos = 0; pos < bytes.size();) {
            const auto count = std::min(stream->max_read_bytes(), bytes.size() - pos);
            if (stream->read_at(pos, bytes.data() + pos, count) != count)
                throw std::runtime_error("incomplete E-mote model stream");
            pos += count;
        }
        // A loose mount can change while a Player still owns its previous
        // model. Only an exact read of the same bytes can share that model.
        if (!identity && !bytes.empty()) {
            match = std::find_if(residents_.begin(), residents_.end(), [&](const Resident& entry) {
                return compatible(entry) && entry.archive->encoded == bytes && !entry.model.expired();
            });
            if (match != residents_.end()) model = match->model.lock();
        }
    }
    if (model) {
        auto archive = match->archive;
        remember(match, model);
        return {std::move(model), std::move(archive)};
    }

    std::size_t used = 0;
    for (const auto& entry : residents_) used += entry.byte_charge;
    const auto evict_idle = [&](std::size_t incoming) {
        // Idle leases yield to new work under the existing resident limits.
        // Any Surface, Player or render plan can still hold a model directly.
        for (auto entry = residents_.begin(); entry != residents_.end() &&
             (residents_.size() >= resident_model_limit || incoming > resident_byte_limit - used);) {
            if (entry->warm_model && entry->model.use_count() == 1) {
                used -= entry->byte_charge;
                entry = residents_.erase(entry);
            } else {
                ++entry;
            }
        }
    };
    evict_idle(0);
    if (residents_.size() >= resident_model_limit)
        throw std::length_error("E-mote resident model count exceeded for " + std::string(key));
    const auto storage = retain_bc3 ? serica::PsbAtlasStorage::retain_bc3 : serica::PsbAtlasStorage::decoded;
    serica::PsbParseOptions options;
    const bool v2 = bytes.size() >= 6 && bytes[4] == 2 && bytes[5] == 0;
    if (!v2 || v2_ == PsbV2Encoding::filtered) options.crypt_seed = 49327924u;
    model = std::make_shared<const serica::PsbModel>(require_serica_api().read_model(bytes, options, storage, role));
    std::size_t added = identity ? 0 : bytes.capacity();
    for (const auto& entry : model->sources) {
        const auto& texture = entry.second.texture;
        added += texture.rgba.capacity() + texture.bc3.capacity();
    }
    for (const auto& chunk : model->extra_chunks) added += chunk.capacity();
    evict_idle(added);
    if (added > resident_byte_limit - used)
        throw std::length_error("E-mote resident model byte budget exceeded for " + std::string(key)
            + " (live=" + std::to_string(residents_.size()) + ", used=" + std::to_string(used)
            + ", incoming=" + std::to_string(added) + ")");
    auto archive = std::make_shared<ArchiveDigest>();
    if (identity) archive->immutable_bytes = std::move(stream);
    else archive->encoded = std::move(bytes);
    residents_.push_back({identity, model, added, archive, retain_bc3, role, {}});
    remember(std::prev(residents_.end()), model);
    return {std::move(model), std::move(archive)};
}

std::shared_ptr<EmoteSurface> PsbEmoteBackend::load(const Resources& resources, std::string_view key,
        const EmoteLayerRequest& request, std::shared_ptr<SurfaceCache> cache,
        std::function<std::uint32_t()> clock, std::shared_ptr<serica::PsbFrameRenderer> renderer) {
    return load(resources, std::vector{std::string(key)}, request, std::move(cache), std::move(clock),
                std::move(renderer));
}

std::shared_ptr<EmoteSurface> PsbEmoteBackend::load(const Resources& resources,
        const std::vector<std::string>& keys, const EmoteLayerRequest& request,
        std::shared_ptr<SurfaceCache> cache, std::function<std::uint32_t()> clock,
        std::shared_ptr<serica::PsbFrameRenderer> renderer) {
    if (keys.empty()) return {};
    if (keys.size() > kMaxEmoteArchives)
        throw std::length_error("E-mote archive count exceeds limit");
    const bool retain_bc3 = renderer && renderer->accepts_bc3_atlases();
    std::shared_ptr<const serica::PsbModel> model;
    std::function<std::string()> digest;
    if (keys.size() == 1) {
        auto loaded = load_archive(resources, keys.back(), serica::PsbArchiveRole::standalone, retain_bc3);
        if (!loaded.first) return {};
        model = std::move(loaded.first);
        digest = [archive = std::move(loaded.second)] { return archive->get(); };
    } else {
        serica::PsbModel bundle;
        std::vector<std::shared_ptr<ArchiveDigest>> parts;
        parts.reserve(keys.size());
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto role = i + 1 == keys.size() ? serica::PsbArchiveRole::primary : serica::PsbArchiveRole::library;
            auto archive = load_archive(resources, keys[i], role, retain_bc3);
            if (!archive.first) return {};
            parts.push_back(std::move(archive.second));
            bundle.archives.push_back(std::move(archive.first));
        }
        if (!require_serica_api().has_base_motion(bundle))
            throw serica::PsbError(serica::PsbErrorCode::invalid, "PSB model collection: base motion is unavailable");
        digest = [parts = std::move(parts)] {
            SHA1 hash;
            hash.update("Selenis PSB archive sequence");
            for (const auto& part : parts) hash.update(part->get());
            return hash.final();
        };
        model = std::make_shared<const serica::PsbModel>(std::move(bundle));
    }
    auto producer = bind_serica_producer(require_serica_api().make_producer(model, std::move(clock), std::move(renderer)));
    const auto canvas = psb_canvas_size(request, *producer->player());
    auto surface = EmoteSurface::create(std::move(cache), std::move(producer), canvas.first, canvas.second);
    surface->set_resource_key(keys.back());
    if (keys.size() > 1)
        surface->set_library_keys(std::vector<std::string>(keys.begin(), std::prev(keys.end())));
    surface->set_model_digest_source(std::move(digest));
    surface->set_progress_enabled(request.progress);
    return surface;
}
}
