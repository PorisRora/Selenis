// SPDX-License-Identifier: GPL-3.0-or-later
#include "serica_producer.hpp"
#include <stdexcept>

namespace selenis {
namespace {
// For a renderer supplied by a third-party embedding, keep its readback lazy.
class ExternalBacking final : public GpuRgbaBacking {
    std::shared_ptr<const serica::GpuRgbaBacking> bytes_;
public:
    explicit ExternalBacking(std::shared_ptr<const serica::GpuRgbaBacking> bytes) : bytes_(std::move(bytes)) {}
    bool content_available() const noexcept override { return bytes_->content_available(); }
    void materialize_rgba(std::vector<unsigned char>& out) const override { bytes_->materialize_rgba(out); }
};

// Producer reuse is keyed to the exact last publication, including host edits.
// Holding this view never pins an obsolete scene texture.
struct PublishedFrame final : serica::GpuRgbaBacking {
    std::weak_ptr<const RgbaImage> source;
    bool content_available() const noexcept override {
        auto img=source.lock();
        return img && img->pixels.content_available();
    }
    void materialize_rgba(std::vector<unsigned char>& out) const override {
        auto img=source.lock();
        if (!img || !img->pixels.content_available()) throw std::logic_error("retired E-mote scene image");
        out.assign(img->pixels.begin(), img->pixels.end());
    }
};

class MotionProducer final : public EmoteSurfaceProducer {
    std::unique_ptr<serica::EmoteSurfaceProducer> inner_;
    std::shared_ptr<PublishedFrame> published_=std::make_shared<PublishedFrame>();
    std::shared_ptr<serica::RgbaImage> view_=std::make_shared<serica::RgbaImage>();
public:
    explicit MotionProducer(std::unique_ptr<serica::EmoteSurfaceProducer> inner) : inner_(std::move(inner)) {}
    serica::EmotePlayer* player() noexcept override { return inner_->player(); }
    std::uint32_t clock_ms() override { return inner_->clock_ms(); }
    void set_framebuffer_size(std::uint32_t w,std::uint32_t h) override { inner_->set_framebuffer_size(w,h); }
    void progress(float step) override { inner_->progress(step); }
    void render_surface(MutableRgbaPixels dest) override {
        inner_->render_surface({dest.data,dest.size,dest.row_bytes,dest.width,dest.height});
    }
    std::optional<RgbaImage> render_surface_image(std::uint32_t w,std::uint32_t h) override {
        auto src=inner_->render_surface_image(w,h);
        if (!src) return std::nullopt;
        RgbaImage image;
        image.width=src->width;
        image.height=src->height;
        image.opaque_gray8_source=src->opaque_gray8_source;
        image.texture_alpha=src->texture_alpha==serica::TextureAlphaRole::rgbx_padding
            ? TextureAlphaRole::rgbx_padding : TextureAlphaRole::coverage;
        if (const auto& backing=src->pixels.gpu_backing()) {
            auto native=std::dynamic_pointer_cast<const GpuRgbaBacking>(backing);
            if (!native) native=std::make_shared<ExternalBacking>(backing);
            image.pixels=RgbaPixels(std::move(native),src->pixels.size());
        } else {
            image.pixels=std::move(src->pixels).take_bytes();
        }
        return image;
    }
    std::unique_ptr<EmoteSurfaceProducer> clone() const override {
        return bind_serica_producer(inner_->clone());
    }
    void completed_frame(std::shared_ptr<const RgbaImage> frame) noexcept override {
        published_->source=frame;
        if (frame) {
            view_->width=frame->width;
            view_->height=frame->height;
            view_->pixels=serica::RgbaPixels(published_,frame->pixels.size());
        }
        inner_->completed_frame(frame ? view_ : nullptr);
    }
    bool try_reuse_completed_frame(const std::shared_ptr<const RgbaImage>& frame) override {
        return inner_->try_reuse_completed_frame(frame && frame==published_->source.lock() ? view_ : nullptr);
    }
};
}

std::unique_ptr<EmoteSurfaceProducer> bind_serica_producer(std::unique_ptr<serica::EmoteSurfaceProducer> producer) {
    if (!producer) throw std::invalid_argument("missing Serica surface producer");
    return std::make_unique<MotionProducer>(std::move(producer));
}
}
