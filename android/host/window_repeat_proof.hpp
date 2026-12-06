// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/stage_viewport.hpp"
#include "selenis/surface_source_owner.hpp"
#include <array>
#include "window_output_access.hpp"

namespace selenis::android_player {
class WindowRepeatProof {
    template<class T> struct Identity {
        std::weak_ptr<T> owner;
        const void* address = nullptr;
        void set(const std::shared_ptr<T>& ptr) noexcept { owner=ptr; address=ptr.get(); }
        bool matches(const std::shared_ptr<T>& ptr) const noexcept {
            return address==ptr.get() && !owner.owner_before(ptr) && !ptr.owner_before(owner);
        }
    };
    struct Key {
        Identity<const RgbaImage> image;
        Identity<const GpuRgbaBacking> backing;
        Identity<const SurfaceSourceOwner> source;
        Identity<OrdinaryLayerCacheOwner> cache;
        std::optional<std::uint64_t> revision;
        std::array<double, 18> scalar{};
        std::array<std::int64_t, 22> integer{};
        static auto values(const DrawQuad& q) noexcept {
            const auto f=q.source_rectangle.value_or(FloatRect{});
            return std::array<double,18>{q.transform.a,q.transform.b,q.transform.c,q.transform.d,q.transform.tx,q.transform.ty,
                q.bounds.x,q.bounds.y,q.bounds.width,q.bounds.height,q.tint.r,q.tint.g,q.tint.b,q.tint.a,
                f.x,f.y,f.width,f.height};
        }
        static auto flags(const DrawQuad& q) noexcept {
            const auto s=q.source.value_or(PixelRect{}),c=q.clip.value_or(PixelRect{});
            return std::array<std::int64_t,22>{q.source.has_value(),s.x,s.y,s.width,s.height,
                q.clip.has_value(),c.x,c.y,c.width,c.height,q.source_rectangle.has_value(),q.surface_format,
                int(q.sampling),int(q.style.mode),q.style.color_key,q.style.mask_vague,q.style.mask_step,q.style.negative,q.style.grayscale,
                q.image ? q.image->width : 0,q.image ? q.image->height : 0,q.image ? int(q.image->texture_alpha) : 0};
        }
        void set(const DrawQuad& q) noexcept {
            image.set(q.image); source.set(q.source_owner); cache.set(q.ordinary_cache);
            backing.set(q.image ? q.image->pixels.gpu_backing() : nullptr);
            revision=q.captured_source_revision; scalar=values(q); integer=flags(q);
        }
        bool matches(const DrawQuad& q) const noexcept {
            return image.matches(q.image) && source.matches(q.source_owner) && cache.matches(q.ordinary_cache)
                && backing.matches(q.image ? q.image->pixels.gpu_backing() : nullptr)
                && revision==q.captured_source_revision && scalar==values(q) && integer==flags(q);
        }
    };
    std::array<Key,128> keys_{};
    std::size_t count_=0;
    bool valid_=false;
    std::array<double,12> header_{};
    static auto header(const DrawList& l,const StageViewport& v) noexcept {
        return std::array<double,12>{double(l.width),double(l.height),l.clear.r,l.clear.g,l.clear.b,l.clear.a,
            double(v.surface_width),double(v.surface_height),v.scale,v.input_ratio,v.anchor_x,v.anchor_y};
    }
public:
    enum class Reason { eligible, oversized, effect, backing, mutable_image, live_source };
    static Reason coverage(const DrawList& list, const GlesRenderer& renderer) noexcept {
        if(list.commands.size()>128)return Reason::oversized;
        for(const auto& q:list.commands){
            if(q.shader || q.rule_transition || q.ordinary_mask || q.ordinary_mask_transition)return Reason::effect;
            const bool gpu=q.image && q.image->pixels.has_gpu_backing();
            if(gpu && !WindowOutputAccess::owns(renderer,*q.image))return Reason::backing;
            if(q.source_owner){
                if(!q.image || !q.captured_source_revision || q.source_owner->editing() ||
                   q.source_owner->revision()!=*q.captured_source_revision)return Reason::live_source;
                if(q.source_owner->weak_from_this().owner_before(q.source_owner) ||
                   q.source_owner.owner_before(q.source_owner->weak_from_this()))return Reason::live_source;
                try {
                    const auto published=q.source_owner->rgba_image();
                    if(published.get()!=q.image.get() || published.owner_before(q.image) ||
                       q.image.owner_before(published))return Reason::live_source;
                } catch(const std::logic_error&) { return Reason::live_source; }
            } else if(q.captured_source_revision)return Reason::live_source;
            else if(!gpu && q.image && (q.image->immutable_self.lock().get()!=q.image.get()
                    || q.image.owner_before(q.image->immutable_self) || q.image->immutable_self.owner_before(q.image)))
                return Reason::mutable_image;
        }
        return Reason::eligible;
    }
    bool matches(const DrawList& list,const StageViewport& view) const noexcept {
        if(!valid_ || header_!=header(list,view) || count_!=list.commands.size())return false;
        for(std::size_t i=0;i<count_;++i)if(!keys_[i].matches(list.commands[i]))return false;
        return true;
    }
    void clear() noexcept {
        for(std::size_t i=0;i<count_;++i)keys_[i]={};
        count_=0; valid_=false;
    }
    void remember(const DrawList& list,const StageViewport& view) noexcept {
        for(std::size_t i=list.commands.size();i<count_;++i)keys_[i]={};
        count_=list.commands.size();
        for(std::size_t i=0;i<count_;++i)keys_[i].set(list.commands[i]);
        header_=header(list,view); valid_=true;
    }
};
}

