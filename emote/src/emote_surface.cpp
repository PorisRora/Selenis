// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/emote_surface.hpp"
#include "selenis/surfaces.hpp"
#include "selenis/resources.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
class BusyScope final {
public:
    explicit BusyScope(bool& busy) : busy_(busy) {
        if (busy_) throw std::logic_error("E-mote Surface producer reentry is unsupported");
        busy_ = true;
    }
    ~BusyScope() { busy_ = false; }
    BusyScope(const BusyScope&) = delete;
    BusyScope& operator=(const BusyScope&) = delete;
private:
    bool& busy_;
};
class DisplayAdapter final : public EmoteDisplayBackend {
public:
    DisplayAdapter(EmoteSurfaceProducer& producer, const SurfaceSource& source,
                   std::uint64_t source_revision, unsigned width, unsigned height)
        : producer_(producer), source_(source), source_revision_(source_revision),
          width_(width), height_(height) {}
    void set_framebuffer_size(std::uint32_t width, std::uint32_t height) override {
        producer_.set_framebuffer_size(width, height);
    }
    std::uint32_t clock_ms() override { return producer_.clock_ms(); }
    void progress(float step) override { producer_.progress(step); }
    void render_surface() override {
        const auto candidate=unchanged_source() ? source_->rgba_image() : nullptr;
        if (producer_.try_reuse_completed_frame(candidate)) {
            if (!candidate || !unchanged_source() || source_->rgba_image()!=candidate)
                throw std::logic_error("E-mote completed Source changed during reuse qualification");
            reused=true;
            return;
        }
        const auto bytes=std::size_t(width_)*height_*4;
        if (auto gpu_image = producer_.render_surface_image(width_, height_)) {
            if (gpu_image->width != width_ || gpu_image->height != height_
                || gpu_image->pixels.size() != bytes || gpu_image->pixels.capacity() > bytes)
                throw std::length_error("E-mote output allocation exceeds its capacity reservation");
            pixels = std::move(*gpu_image);
            return;
        }
        pixels={width_,height_,std::vector<unsigned char>(bytes)};
        if (pixels.pixels.capacity()>bytes)
            throw std::length_error("E-mote output allocation exceeds its capacity reservation");
        producer_.render_surface({pixels.pixels.data(),pixels.pixels.size(),std::size_t(width_)*4,width_,height_});
    }
    bool reused=false;
    RgbaImage pixels;
private:
    bool unchanged_source() const noexcept {
        return source_revision_ && source_ && !source_->editing() && source_->revision()==source_revision_;
    }
    EmoteSurfaceProducer& producer_;
    const SurfaceSource& source_;
    std::uint64_t source_revision_;
    unsigned width_,height_;
};
} // namespace

EmoteSurface::EmoteSurface(std::shared_ptr<SurfaceCache> cache,
    std::unique_ptr<EmoteSurfaceProducer> producer, std::uint32_t width, std::uint32_t height)
    : owner_(std::this_thread::get_id()), cache_(std::move(cache)),
      producer_(std::move(producer)), width_(width), height_(height) {
    if (!cache_ || !producer_)
        throw std::invalid_argument("E-mote Surface requires actual cache and producer owners");
    if (!width_ || !height_
        || std::size_t(width_) > std::numeric_limits<std::size_t>::max() / height_ / 4)
        throw std::length_error("E-mote Surface dimensions exceed the dense pixel domain");
}
EmoteSurface::EmoteSurface(std::shared_ptr<SurfaceCache> cache)
    : owner_(std::this_thread::get_id()), cache_(std::move(cache)),
      width_(0), height_(0), display_{false, 0} {}
EmoteSurface::~EmoteSurface() = default;
std::shared_ptr<EmoteSurface> EmoteSurface::create(std::shared_ptr<SurfaceCache> cache,
    std::unique_ptr<EmoteSurfaceProducer> producer, std::uint32_t width, std::uint32_t height) {
    return std::shared_ptr<EmoteSurface>(new EmoteSurface(
        std::move(cache), std::move(producer), width, height));
}
void EmoteSurface::require_owner() const {
    if (owner_ != std::this_thread::get_id())
        throw std::logic_error("E-mote Surface requires its serial owner thread");
}
const void* EmoteSurface::identity() const noexcept { return this; }
std::uint32_t EmoteSurface::width() const noexcept { return width_; }
std::uint32_t EmoteSurface::height() const noexcept { return height_; }
const std::shared_ptr<SurfaceCache>& EmoteSurface::cache() const noexcept { return cache_; }
std::size_t EmoteSurface::declared_metadata_bytes() const noexcept {
    std::size_t library_bytes = library_keys_.capacity() * sizeof(std::string);
    for (const auto& key : library_keys_) library_bytes += key.capacity();
    return sizeof(EmoteSurface) + library_bytes + (resource_key_.empty() ? 0 : resource_key_.capacity())
        + (model_digest_.empty() && !model_digest_source_ ? 0 : model_digest_.capacity());
}
serica::EmotePlayer* EmoteSurface::player() const { require_owner(); return producer_ ? producer_->player() : nullptr; }
SurfaceSource EmoteSurface::source() const { require_owner(); return source_; }
std::shared_ptr<const RgbaImage> EmoteSurface::image() const {
    require_owner();
    return source_ ? source_->rgba_image() : std::shared_ptr<const RgbaImage>{};
}
std::uint64_t EmoteSurface::revision() const { require_owner(); return revision_; }
EmoteDisplayState EmoteSurface::display_state() const { require_owner(); return display_; }
void EmoteSurface::set_resource_key(std::string key) {
    require_owner();
    auto normalized = resource_key(key);
    if (normalized == resource_key_) return;
    if (metadata_sealed_ || !resource_key_.empty())
        throw std::logic_error("E-mote Surface model key is already bound");
    resource_key_ = std::move(normalized);
}
void EmoteSurface::set_library_keys(std::vector<std::string> keys) {
    require_owner();
    if (keys.size() >= kMaxEmoteArchives)
        throw std::length_error("E-mote archive count exceeds limit");
    for (auto& key : keys) key = resource_key(key);
    if (keys == library_keys_) return;
    if (metadata_sealed_ || !library_keys_.empty())
        throw std::logic_error("E-mote Surface library keys are already bound");
    library_keys_ = std::move(keys);
}
namespace {
void require_model_sha1(std::string_view digest) {
    if (digest.size() != 40 || !std::all_of(digest.begin(), digest.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    })) throw std::invalid_argument("E-mote model SHA1 must contain 40 lowercase hex digits");
}
} // namespace

void EmoteSurface::set_model_digest(std::string digest) {
    require_owner();
    require_model_sha1(digest);
    if (digest == model_digest_) return;
    if (metadata_sealed_ || model_digest_source_ || !model_digest_.empty())
        throw std::logic_error("E-mote Surface model digest is already bound");
    model_digest_.assign(digest.data(), digest.size());
}
void EmoteSurface::set_model_digest_source(std::function<std::string()> source) {
    require_owner();
    if (!source) throw std::invalid_argument("E-mote Surface model digest source is empty");
    if (metadata_sealed_ || model_digest_source_ || !model_digest_.empty())
        throw std::logic_error("E-mote Surface model digest is already bound");
    model_digest_.reserve(40);
    model_digest_source_ = std::move(source);
}
const std::string& EmoteSurface::get_model_digest() const {
    if (model_digest_source_) {
        require_owner();
        auto digest = model_digest_source_();
        require_model_sha1(digest);
        model_digest_.assign(digest.data(), digest.size());
        model_digest_source_ = {};
    }
    return model_digest_;
}
void EmoteSurface::restore_output(SurfaceSource source, EmoteDisplayState display,
        std::uint64_t revision) {
    require_owner();
    BusyScope busy(busy_);
    if (metadata_sealed_ || revision_ || source_)
        throw std::logic_error("E-mote restore requires an unbound cold Surface");
    if (bool(source) != (revision != 0))
        throw std::invalid_argument("E-mote output and revision disagree");
    if (source && (source->editing() || source->format() != SurfaceSourceFormat::rgba
            || source->width() != width_ || source->height() != height_
            || cache_->source_for_image(source->rgba_image()) != source))
        throw std::invalid_argument("E-mote output requires a completed RGBA frame from its model cache");
    source_ = std::move(source);
    display_ = display;
    revision_ = revision;
}
void EmoteSurface::set_progress_enabled(bool enabled) {
    require_owner();
    BusyScope busy(busy_);
    display_.progress_enabled = enabled;
}
void EmoteSurface::display() {
    require_owner();
    BusyScope busy(busy_);
    if (!producer_ || !producer_->player()) return;
    if (revision_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("E-mote Surface publication revision exhausted");
    const auto bytes = std::size_t(width_) * height_ * 4;
    auto prepared = cache_->prepare_source_output(width_, height_, SurfaceSourceFormat::rgba, bytes);
    DisplayAdapter adapter(*producer_,source_,completed_source_revision_,width_,height_);
    display_.display(&adapter,width_,height_);
    if (adapter.reused) {
        ++revision_;
        return;
    }
    auto next=prepared.commit(std::move(adapter.pixels));
    source_.swap(next);
    completed_source_revision_=source_->revision();
    ++revision_;
    producer_->completed_frame(source_->rgba_image());
}
std::shared_ptr<EmoteSurface> EmoteSurface::clone(bool copy_state) const {
    require_owner();
    BusyScope busy(busy_);
    if (!copy_state || !producer_) {
        auto result = std::shared_ptr<EmoteSurface>(new EmoteSurface(cache_));
        if (copy_state) result->display_ = display_;
        return result;
    }
    auto producer = producer_->clone();
    if (!producer)
        throw std::runtime_error("E-mote producer clone returned no owning producer");
    const auto* original_player = producer_->player();
    const auto* cloned_player = producer->player();
    if (original_player && (!cloned_player || cloned_player == original_player))
        throw std::logic_error("E-mote producer clone requires an independent live Player");
    auto result = create(cache_, std::move(producer), width_, height_);
    result->display_ = display_;
    result->resource_key_ = resource_key_;
    result->model_digest_ = model_digest_;
    result->model_digest_source_ = model_digest_source_;
    if (result->model_digest_source_) result->model_digest_.reserve(40);
    result->library_keys_ = library_keys_;
    result->metadata_sealed_ = metadata_sealed_;
    return result;
}
} // namespace selenis
