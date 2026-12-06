// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/layer_shaders.hpp"
#include "selenis/ordinary_mask_transition.hpp"
#include <algorithm>
#include <set>
#include <stdexcept>
namespace selenis {
namespace {
bool same_rect(const PixelRect& a,const PixelRect& b){return a.x==b.x && a.y==b.y && a.width==b.width && a.height==b.height;}
bool same_rect(const FloatRect& a,const FloatRect& b){return a.x==b.x && a.y==b.y && a.width==b.width && a.height==b.height;}
template<class T>bool same_optional_rect(const std::optional<T>& a,const std::optional<T>& b){return bool(a)==bool(b) && (!a || same_rect(*a,*b));}
bool same_input(const DrawQuad& a,const DrawQuad& b){
 const auto& x=a.transform;const auto& y=b.transform;
 return a.image==b.image && a.source_owner==b.source_owner && a.captured_source_revision==b.captured_source_revision
  && x.a==y.a && x.b==y.b && x.c==y.c && x.d==y.d && x.tx==y.tx && x.ty==y.ty
  && same_rect(a.bounds,b.bounds) && same_optional_rect(a.source,b.source)
  && same_optional_rect(a.source_rectangle,b.source_rectangle) && same_optional_rect(a.clip,b.clip)
  && a.sampling==b.sampling && a.ordinary_mask==b.ordinary_mask
  && a.style.mask_vague==b.style.mask_vague && a.style.mask_step==b.style.mask_step
  && bool(a.rule_transition)==bool(b.rule_transition)
  && (!a.rule_transition || (a.rule_transition->mask==b.rule_transition->mask
       && a.rule_transition->step==b.rule_transition->step && a.rule_transition->vague==b.rule_transition->vague));
}
}
struct PreparedOrdinaryLayerCaches::Data {
    struct Entry {
        std::shared_ptr<OrdinaryLayerCacheOwner> owner;
        std::shared_ptr<RgbaImage> pixels;
        std::shared_ptr<const RgbaImage> output,previous;
        PixelRect area;
        std::optional<DrawQuad> key;
        bool reused=false,transformed=false;
    };
    const DrawQuad* first=nullptr;
    std::vector<Entry> entries;
    std::size_t used=0,limit=0,textures=0,max_textures=0;
    void charge(std::size_t n) {
        if(n>limit-used)throw std::length_error("ordinary cache display texture budget exceeded");
        used+=n;
    }
};
PreparedOrdinaryLayerCaches::PreparedOrdinaryLayerCaches(const DrawList& draw,const PreparedOrdinaryMaskDraws& mask_draws,RenderLimits limits) {
    if(std::none_of(draw.commands.begin(),draw.commands.end(),[](const auto& q){return bool(q.ordinary_cache);}))return;
    auto data=std::make_unique<Data>();data->first=draw.commands.data();data->limit=limits.max_texture_bytes;
    data->entries.resize(draw.commands.size());
    std::set<const void*> images;std::set<const OrdinaryMaskImage*> masks;
    std::set<const RuleTransitionMask*> rules;
    const auto image=[&](const std::shared_ptr<const RgbaImage>& value){if(value && images.insert(value.get()).second)data->charge(value->pixels.capacity());};
    for(std::size_t i=0;i<draw.commands.size();++i){const auto& q=draw.commands[i];
        image(q.image);
        if(q.ordinary_mask_transition){const auto held=q.ordinary_mask_transition->derived_surface();
            if(held && images.insert(held->pixel_backing_identity()).second)data->charge(held->pixel_bytes());}
        if(const auto* derived=mask_draws.sample(q))
            if(images.insert(derived->owner->pixel_backing_identity()).second)data->charge(derived->owner->pixel_bytes());
        if(q.ordinary_mask && masks.insert(q.ordinary_mask.get()).second){data->charge(q.ordinary_mask->values.capacity());data->charge(q.ordinary_mask->retained_source_bytes);}
        if(q.rule_transition && rules.insert(q.rule_transition->mask.get()).second)data->charge(q.rule_transition->mask->values.capacity());
        if(q.shader)for(const auto& texture:q.shader->textures)image(texture.image);
        if(q.ordinary_cache){auto& item=data->entries[i];item.owner=q.ordinary_cache;item.previous=q.ordinary_cache->image();image(item.previous);
            if(const auto* old=q.ordinary_cache->retained_input()){image(old->image);
                if(old->ordinary_mask && masks.insert(old->ordinary_mask.get()).second){data->charge(old->ordinary_mask->values.capacity());data->charge(old->ordinary_mask->retained_source_bytes);}
                if(old->rule_transition && rules.insert(old->rule_transition->mask.get()).second)data->charge(old->rule_transition->mask->values.capacity());}
        }
    }
    data->textures=images.size()+masks.size()+rules.size();data->max_textures=limits.max_textures;
    if(data->textures>data->max_textures)throw std::length_error("ordinary retained cache texture count exceeded");
    data_=std::move(data);
}
PreparedOrdinaryLayerCaches::~PreparedOrdinaryLayerCaches()=default;
void PreparedOrdinaryLayerCaches::begin(const DrawQuad& q,PixelRect area) {
    if(!data_ || !q.ordinary_cache || !q.image || area.width<=0 || area.height<=0)return;
    auto& entry=data_->entries.at(std::size_t(&q-data_->first));
    if(entry.output)throw std::logic_error("ordinary cache command entered twice");
    entry.area=area;entry.key=q;entry.key->ordinary_cache.reset();entry.key->ordinary_mask_transition.reset();
    entry.key->shader.reset();
    if(entry.owner->image_ && entry.owner->key_ && same_rect(entry.owner->area_,area)
        && same_input(*entry.owner->key_,q)){
        entry.output=entry.owner->image_;entry.reused=true;entry.transformed=entry.owner->transformed_;return;
    }
    const auto& t=q.transform;const auto source=image_source_rectangle(q);
    if(t.a==1 && t.b==0 && t.c==0 && t.d==1 && !q.source && !q.source_rectangle
        && !q.ordinary_mask && !q.rule_transition && source.width==q.bounds.width && source.height==q.bounds.height){
        entry.output=q.image;return; // Native identity/no mask/no crop foreground alias.
    }
    if(data_->textures==data_->max_textures)throw std::length_error("ordinary cache texture count exceeded");
    ++data_->textures;
    const auto bytes=std::size_t(area.width)*std::size_t(area.height)*4;
    data_->charge(bytes);
    auto image=std::make_shared<RgbaImage>();image->width=unsigned(area.width);image->height=unsigned(area.height);
    image->pixels.resize(bytes,0);
    if(image->pixels.capacity()>bytes)data_->charge(image->pixels.capacity()-bytes);
    entry.pixels=std::move(image);entry.output=entry.pixels;entry.transformed=true;
}
std::array<unsigned char,4> PreparedOrdinaryLayerCaches::capture(const DrawQuad& q,int x,int y,
    const std::array<unsigned char,4>& foreground) {
    if(!data_ || !q.ordinary_cache)return foreground;
    auto& item=data_->entries.at(std::size_t(&q-data_->first));
    if(item.reused && item.transformed){
        const auto at=(std::size_t(y-item.area.y)*item.output->width+std::size_t(x-item.area.x))*4;
        const auto* p=item.output->pixels.data()+at;return {p[0],p[1],p[2],p[3]};
    }
    if(!item.pixels)return foreground;
    const auto offset=(std::size_t(y-item.area.y)*item.pixels->width+std::size_t(x-item.area.x))*4;
    auto* target=item.pixels->pixels.data()+offset;
    std::copy(foreground.begin(),foreground.end(),target);
    return {target[0],target[1],target[2],target[3]};
}
void PreparedOrdinaryLayerCaches::publish() noexcept {
    if(!data_)return;
    for(auto& entry:data_->entries)if(entry.owner && entry.output){
        entry.owner->image_.swap(entry.output);entry.owner->key_.swap(entry.key);
        entry.owner->area_=entry.area;entry.owner->transformed_=entry.transformed;
    }
}
} // namespace selenis
