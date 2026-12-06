// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_property_owner.hpp"
#include "selenis/emote_surface.hpp"
#include "pointer_identity_set.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include "selenis/ordinary_mask_transition.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/layer_event_owner.hpp"
#include "selenis/anime_commands.hpp"
#include "selenis/surface_source_owner.hpp"
#include "selenis/layer_commands.hpp"
#include <algorithm>
#include <atomic>
#include <limits>
#include <set>
#include <stdexcept>

namespace selenis {
namespace {
struct PropertyAuthority {
    struct OwnerBudgetReceipt {
        std::uint64_t event_growth = 0, membership_growth = 0, animation_growth = 0;
        std::size_t event_upper = 0, animation_upper = 0;
        bool valid = false;
    };
    explicit PropertyAuthority(std::uint64_t value) : generation(value) {}
    std::uint64_t generation = 0;
    mutable std::size_t reserved_metadata = 0;
    mutable std::uint64_t owned_revision = 1;
    mutable std::uint64_t glyph_revision=1;
    void revise_glyphs() const noexcept {
        if (glyph_revision!=std::numeric_limits<std::uint64_t>::max()) ++glyph_revision;
    }
    // Descriptor values are immutable. Account their actual declared capacities
    // at publication and last-lease release; event/animation cells stay separate.
    // Only last-lease releases may run off the serial publication thread.
    mutable std::atomic<std::size_t> live_value_bytes{0},live_owners{0};
    mutable std::uint64_t event_membership_growth = 0;
    mutable OwnerBudgetReceipt owner_budget;
    void revise_owned_values() const noexcept {
        if (owned_revision != std::numeric_limits<std::uint64_t>::max()) ++owned_revision;
    }
    void include_event(std::size_t value) const noexcept {
        const auto maximum=std::numeric_limits<std::uint64_t>::max();
        event_membership_growth=value>maximum-event_membership_growth
            ? maximum : event_membership_growth+value;
    }
};
void alias(const LayerSurfaceAlias& value) {
    switch (value.availability) {
    case LayerSurfaceAvailability::unsupported:
    case LayerSurfaceAvailability::absent:
        if (value.image || value.source_owner)
            throw std::invalid_argument("nonavailable property surface retains a source");
        return;
    case LayerSurfaceAvailability::available:
        if (!value.image&&!value.source_owner) throw std::invalid_argument("available property surface lacks its owner");
        if (value.image&&value.source_owner)
            throw std::invalid_argument("property surface must select a live source or an immutable pixel alias");
        if (value.source_owner&&value.source_owner->format()==SurfaceSourceFormat::gray8)
            throw std::logic_error("gray live property surface queries are unsupported");
        return;
    }
    throw std::invalid_argument("unknown property surface availability");
}
std::size_t add(std::size_t a, std::size_t b) {
    if (b > std::numeric_limits<std::size_t>::max() - a)
        throw std::length_error("property metadata size overflow");
    return a + b;
}
std::size_t multiply(std::size_t count, std::size_t width) {
    if (count > std::numeric_limits<std::size_t>::max() / width)
        throw std::length_error("property metadata size overflow");
    return count * width;
}
std::size_t bytes(const LayerPropertyValue& value) {
    std::size_t total = sizeof(LayerPropertyValue);
    // Conservative per-value outer-owner metadata: shared Surface aliases can
    // charge this fixed size more than once. Pixels stay in SurfaceCache and
    // producer/device private heaps remain their separate declared authority.
    if (value.emote_surface) total=add(total,value.emote_surface->declared_metadata_bytes());
    if(value.node.matrix_cache)total=add(total,sizeof(LayerMatrixCache));
    if(value.node.ordinary_cache)total=add(total,sizeof(OrdinaryLayerCacheOwner));
    if(value.node.ordinary_mask_transition)total=add(total,sizeof(OrdinaryMaskTransitionOwner));
    total = add(total, value.node.properties.sibling_name.capacity());
    total = add(total, value.shader.shader.capacity());
    total = add(total, multiply(value.shader.constants.capacity(), sizeof(LayerShaderConstant)));
    total = add(total, multiply(value.shader.textures.capacity(), sizeof(LayerShaderTexture)));
    for (const auto& item : value.shader.constants) {
        total = add(total, item.name.capacity());
        total = add(total, multiply(item.values.capacity(), sizeof(float)));
    }
    for (const auto& item : value.shader.textures) {
        total = add(total, item.name.capacity());
        total = add(total, item.resource.capacity());
    }
    // Source pixels, masks, envelopes and executable shader bindings already
    // have their owning module budgets. This is not a physical RSS ceiling.
    return total;
}
void validate(const LayerPropertyValue& value, bool unbound_cold = false) {
    if (value.emote_output_published && !value.emote_surface)
        throw std::invalid_argument("published E-mote output has no actual Surface owner");
    if (unbound_cold && (value.node.kind != SceneNodeKind::emote_pending || value.emote_surface
            || value.emote_output_published || value.animation_state || !value.group_backlink.expired()
            || value.surface.source_owner || value.surface.image))
        throw std::invalid_argument("imported E-mote placeholder must be an unbound cold descriptor");
    if (!unbound_cold && value.node.kind == SceneNodeKind::emote_pending
        && (!value.emote_surface || value.emote_output_published
            || value.node.bounds.width != value.emote_surface->width()
            || value.node.bounds.height != value.emote_surface->height()))
        throw std::invalid_argument("cold E-mote descriptor requires its actual model dimensions");
    (void)compose_layer_transform(value.transform);
    validate_scene_node(value.node);
    validate_layer_shader_binding_metadata(value.shader);
    if (value.color_multiply > 0xffffffU)
        throw std::invalid_argument("property color multiply exceeds its supported packed domain");
    alias(value.surface); alias(value.cache);
    if (value.node.kind == SceneNodeKind::image
        && (value.surface.availability != LayerSurfaceAvailability::available
            || (value.node.source_owner ? value.surface.source_owner != value.node.source_owner
                : value.surface.source_owner || value.surface.image != value.node.image)))
        throw std::invalid_argument("image property surface must retain its actual node source");
}
}
LayerPropertyValue prepare_layer_property_surface(LayerPropertyValue value,
    std::shared_ptr<SurfaceSourceOwner> source) {
    if (value.animation_state||(value.node.kind==SceneNodeKind::group && value.group_backlink.lock()))
        throw std::logic_error("Group PropertyHolder is not a supported ordinary image SetSurface receiver");
    if (!source||source->format()==SurfaceSourceFormat::gray8)
        throw std::invalid_argument("actual SetSurface supports a nonnull RGBX/RGBA source owner");
    auto& node=value.node;
    const auto requested=node.requested_source_rectangle;
    const auto integer=node.requested_source;
    node.kind=SceneNodeKind::image; node.image.reset(); node.surface_layer_use.reset(); node.source_owner=source;
    node.surface_format=unsigned(source->format());
    node.logical_envelope.reset(); node.intermediate_allocation.reset(); node.intermediate={};
    node.ordinary_mask.reset(); node.ordinary_mask_transition.reset();
    node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
    value.cache={LayerSurfaceAvailability::absent,{},{}};
    value.surface={LayerSurfaceAvailability::available,{},std::move(source)};
    node.requested_source.reset(); node.requested_source_rectangle.reset();
    node.source.reset(); node.source_rectangle.reset();
    node.bounds={0,0,double(node.source_owner->width()),double(node.source_owner->height())};
    if (requested) assign_layer_clip(node,*requested);
    else if (integer) assign_layer_clip(node,{double(integer->x),double(integer->y),double(integer->width),double(integer->height)});
    validate(value); return value;
}

struct LayerPropertyView::Data {
    std::shared_ptr<const PropertyAuthority> authority;
    LayerPropertyOwnerId id = 0;
    std::uint64_t revision = 1;
    std::shared_ptr<const LayerPropertyValue> value;
    std::size_t value_bytes = 0;
    bool accounted = false;
    bool text_glyph = false;
    void account() noexcept {
        authority->live_value_bytes.fetch_add(sizeof(Data)+value_bytes,std::memory_order_relaxed);
        authority->live_owners.fetch_add(1,std::memory_order_relaxed);
        accounted=true;
    }
    ~Data() {
        if (!accounted) return;
        // As with an expired weak registry entry, this owner ceases to count
        // before releasing its members (which may invoke resource deleters).
        authority->live_value_bytes.fetch_sub(sizeof(Data)+value_bytes,std::memory_order_relaxed);
        authority->live_owners.fetch_sub(1,std::memory_order_relaxed);
    }
};
bool LayerPropertyView::valid() const noexcept { return bool(data_); }
LayerPropertyOwnerId LayerPropertyView::identity() const noexcept { return data_ ? data_->id : 0; }
std::uint64_t LayerPropertyView::generation() const noexcept {
    return data_ ? data_->authority->generation : 0;
}
std::uint64_t LayerPropertyView::revision() const noexcept { return data_ ? data_->revision : 0; }
bool LayerPropertyView::same_owner(const LayerPropertyView& other) const noexcept {
    return data_ == other.data_;
}
LayerPropertyValue LayerPropertyView::snapshot() const {
    if (!data_) throw std::logic_error("empty property view");
    auto value=*data_->value;
    // Cold subtype descriptors retain old immutable aliases for copy/retirement
    // only. Public surface/cache queries must not expose them as clone output.
    if (!value.emote_surface || value.emote_output_published) value.cache=cache();
    return value;
}
const LayerPropertyValue* LayerPropertyView::value_readonly() const noexcept {
    return data_ ? data_->value.get() : nullptr;
}
std::size_t LayerPropertyView::lease_count() const noexcept { return data_.use_count(); }
LayerRenderStyle LayerPropertyView::render_style() const {
    if (!data_) throw std::logic_error("empty property view");
    return data_->value->node.style;
}
LayerTransformState LayerPropertyView::transform() const {
    if (!data_) throw std::logic_error("empty property view");
    return data_->value->transform;
}
LayerSurfaceAlias LayerPropertyView::surface() const {
    if (!data_) throw std::logic_error("empty property view");
    if (data_->value->emote_surface && !data_->value->emote_output_published)
        throw std::logic_error("cold E-mote property has no published Surface output");
    return data_->value->surface;
}
LayerSurfaceAlias LayerPropertyView::cache() const {
    if (!data_) throw std::logic_error("empty property view");
    if (data_->value->emote_surface && !data_->value->emote_output_published)
        throw std::logic_error("cold E-mote property has no published cache output");
    if(const auto& owner=data_->value->node.ordinary_cache)
        if(const auto image=owner->image())return {LayerSurfaceAvailability::available,image,{}};
    return data_->value->cache;
}
std::shared_ptr<LayerEventHolder> LayerPropertyView::event_state() const {
    if (!data_) throw std::logic_error("empty property view");
    return data_->value->event_state;
}
std::shared_ptr<LayerAnimationState> LayerPropertyView::animation_state() const {
    if (!data_) throw std::logic_error("empty property view");
    return data_->value->animation_state;
}
std::shared_ptr<LayerGroupOwner> LayerPropertyView::group_backlink() const {
    if (!data_) throw std::logic_error("empty property view");
    return data_->value->group_backlink.lock();
}
struct LayerPropertyEdit::Data {
    struct Write {
        LayerPropertyView owner;
        std::uint64_t revision = 0;
        std::shared_ptr<const LayerPropertyValue> value;
        std::size_t value_bytes = 0;
    };
    std::shared_ptr<const PropertyAuthority> authority;
    std::vector<Write> writes;
    std::size_t reserved_metadata = 0;
    std::size_t retired_metadata = 0;
    bool committed = false;
    ~Data() {
        if (authority) authority->reserved_metadata -= reserved_metadata;
    }
};
LayerPropertyEdit::LayerPropertyEdit() = default;
LayerPropertyEdit::~LayerPropertyEdit() = default;
LayerPropertyEdit::LayerPropertyEdit(LayerPropertyEdit&&) noexcept = default;
LayerPropertyEdit& LayerPropertyEdit::operator=(LayerPropertyEdit&&) noexcept = default;
bool LayerPropertyEdit::committed() const noexcept { return data_ && data_->committed; }
const LayerPropertyValue* LayerPropertyEdit::candidate(const LayerPropertyView& owner) const noexcept {
    if (!data_ || data_->committed) return nullptr;
    for (const auto& write : data_->writes)
        if (write.owner.same_owner(owner)) return write.value.get();
    return nullptr;
}
void LayerPropertyEdit::retire() noexcept { data_.reset(); }
struct LayerPropertyOwners::Impl {
    std::shared_ptr<const PropertyAuthority> authority;
    LayerPropertyOwnerLimits limits;
    LayerPropertyOwnerId next_id = 1;
    std::vector<std::weak_ptr<LayerPropertyView::Data>> owners;
    LayerPropertyOwnerStats stats() const {
        authority->owner_budget.valid=false;
        const auto membership=authority->event_membership_growth;
        const auto growth=LayerEventHolder::cumulative_metadata_growth();
        const auto animation_growth=LayerAnimationState::cumulative_metadata_growth();
        LayerPropertyOwnerStats result;
        result.live_metadata_bytes = add(sizeof(PropertyAuthority),
            multiply(owners.capacity(), sizeof(owners.front())));
        detail::PointerIdentitySet<LayerPropertyOwners::maximum_owners> events(owners.size());
        detail::PointerIdentitySet<LayerPropertyOwners::maximum_owners> animations(owners.size());
        for (const auto& reference : owners) if (const auto owner = reference.lock()) {
            result.live_metadata_bytes = add(result.live_metadata_bytes,
                add(sizeof(LayerPropertyView::Data), bytes(*owner->value)));
            const auto& event = owner->value->event_state;
            if (event && events.insert(event.get())) {
                result.event_metadata_bytes = add(result.event_metadata_bytes, event->payload_bytes());
            }
            const auto& animation=owner->value->animation_state;
            if (animation && animations.insert(animation.get())) {
                result.animation_metadata_bytes=add(result.animation_metadata_bytes,animation->metadata_bytes());
            }
            ++result.owner_count;
        }
        result.prepared_retired_metadata_bytes = authority->reserved_metadata;
        result.total_metadata_bytes = add(add(add(result.live_metadata_bytes,
            result.event_metadata_bytes),result.animation_metadata_bytes), result.prepared_retired_metadata_bytes);
        const auto maximum=std::numeric_limits<std::uint64_t>::max();
        if (membership==authority->event_membership_growth
            && animation_growth==LayerAnimationState::cumulative_metadata_growth()
            && membership!=maximum && growth!=maximum && animation_growth!=maximum) {
            authority->owner_budget={growth,membership,animation_growth,
                result.event_metadata_bytes,result.animation_metadata_bytes,true};
        }
        return result;
    }
    std::size_t registry_bytes() const {
        return multiply(owners.capacity(),sizeof(owners.front()));
    }
    bool upper_bound(LayerPropertyOwnerStats& result) const {
        const auto& receipt=authority->owner_budget;
        const auto growth=LayerEventHolder::cumulative_metadata_growth();
        const auto membership=authority->event_membership_growth;
        const auto maximum=std::numeric_limits<std::uint64_t>::max();
        const auto animation_growth=LayerAnimationState::cumulative_metadata_growth();
        if (!receipt.valid || growth==maximum || membership==maximum || animation_growth==maximum
            || growth<receipt.event_growth || membership<receipt.membership_growth
            || animation_growth<receipt.animation_growth) return false;
        // All admitted new cells contribute their full payload, including cells
        // allocated before the previous observation. Aliases and unrelated
        // global growth can overestimate; only exact stats may reject a budget.
        const auto event_delta=growth-receipt.event_growth;
        const auto membership_delta=membership-receipt.membership_growth;
        const auto size_max=std::numeric_limits<std::size_t>::max();
        if (event_delta>size_max-receipt.event_upper
            || membership_delta>size_max-receipt.event_upper-event_delta) return false;
        result.event_metadata_bytes=receipt.event_upper+event_delta+membership_delta;
        result.live_metadata_bytes=add(add(sizeof(PropertyAuthority),registry_bytes()),
            authority->live_value_bytes.load(std::memory_order_relaxed));
        result.owner_count=authority->live_owners.load(std::memory_order_relaxed);
        result.prepared_retired_metadata_bytes=authority->reserved_metadata;
        const auto animation_delta=animation_growth-receipt.animation_growth;
        if (animation_delta>size_max-receipt.animation_upper) return false;
        result.animation_metadata_bytes=receipt.animation_upper+animation_delta;
        result.total_metadata_bytes=result.live_metadata_bytes;
        for (const auto charge : {result.event_metadata_bytes, result.animation_metadata_bytes,
                                  result.prepared_retired_metadata_bytes}) {
            if (charge>size_max-result.total_metadata_bytes) return false;
            result.total_metadata_bytes+=charge;
        }
        return true;
    }
    struct Admission {
        const Impl& impl;
        LayerPropertyOwnerStats value;
        std::size_t initial_registry_bytes;
        bool exact=false;
        explicit Admission(const Impl& source) : impl(source),initial_registry_bytes(source.registry_bytes()) {
            if (!impl.upper_bound(value)) refresh();
        }
        void refresh() {
            value=impl.stats();
            // A create may already have reserved its replacement weak vector.
            // Keep the original allocation in the preparation peak while the
            // caller separately checks the proposed/actual replacement size.
            value.total_metadata_bytes=add(value.total_metadata_bytes-impl.registry_bytes(),initial_registry_bytes);
            exact=true;
        }
        bool fits(std::size_t extra,std::size_t maximum) const noexcept {
            return extra<=maximum && value.total_metadata_bytes<=maximum-extra;
        }
        bool admit(std::size_t extra,std::size_t maximum) {
            if (fits(extra,maximum)) return true;
            if (!exact) refresh();
            return fits(extra,maximum);
        }
    };
    bool retains_event(const LayerEventHolder* event) const noexcept {
        for (const auto& reference : owners) if (const auto owner = reference.lock())
            if (owner->value->event_state.get() == event) return true;
        return false;
    }
    bool retains_animation(const LayerAnimationState* animation) const noexcept {
        for (const auto& reference:owners) if (const auto owner=reference.lock())
            if (owner->value->animation_state.get()==animation) return true;
        return false;
    }
};
LayerPropertyOwners::LayerPropertyOwners(std::uint64_t generation, LayerPropertyOwnerLimits limits)
    : impl_(std::make_unique<Impl>()) {
    if (!generation || !limits.max_owners || limits.max_owners > maximum_owners || !limits.max_metadata_bytes)
        throw std::invalid_argument("property owners require a nonzero generation and budgets");
    impl_->authority = std::make_shared<const PropertyAuthority>(generation);
    impl_->limits = limits;
}
LayerPropertyOwners::~LayerPropertyOwners() = default;
std::uint64_t LayerPropertyOwners::generation() const noexcept { return impl_->authority->generation; }
void LayerPropertyOwners::mark_text_glyph(const LayerPropertyView& cell) noexcept {
    if (!owns(cell)) std::terminate();
    cell.data_->text_glyph=true;
    impl_->authority->revise_glyphs();
}
std::uint64_t LayerPropertyOwners::glyph_revision() const noexcept {
    const auto revision=impl_->authority->glyph_revision;
    return revision==std::numeric_limits<std::uint64_t>::max() ? 0 : revision;
}
OwnedMetadataVersion LayerPropertyOwners::owned_value_version() const noexcept {
    return {impl_->authority,impl_->authority->owned_revision};
}
LayerPropertyOwnerStats LayerPropertyOwners::stats() const { return impl_->stats(); }
bool LayerPropertyOwners::metadata_within_budget(std::size_t maximum) const {
    Impl::Admission admission(*impl_);
    return admission.admit(0,maximum);
}
bool LayerPropertyOwners::owns(const LayerPropertyView& view) const noexcept {
    return view.data_ && view.data_->authority == impl_->authority;
}
LayerPropertyView LayerPropertyOwners::create(LayerPropertyValue value) {
    return create_impl(std::move(value),false);
}
LayerPropertyView LayerPropertyOwners::create_restored_emote_placeholder(LayerPropertyValue value) {
    return create_impl(std::move(value),true);
}
LayerPropertyView LayerPropertyOwners::create_impl(LayerPropertyValue value, bool unbound_cold) {
    if(!value.node.matrix_cache)value.node.matrix_cache=std::make_shared<LayerMatrixCache>();
    if(value.node.kind==SceneNodeKind::image && !value.node.ordinary_cache){
        value.node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>();
        if(value.cache.image)value.node.ordinary_cache->restore(value.cache.image);
        if(value.cache.availability==LayerSurfaceAvailability::unsupported)value.cache.availability=LayerSurfaceAvailability::absent;
    }
    validate(value,unbound_cold);
    Impl::Admission admission(*impl_);
    const auto value_bytes=bytes(value);
    const auto descriptor_bytes=add(sizeof(LayerPropertyView::Data),value_bytes);
    if (admission.value.owner_count >= impl_->limits.max_owners
        || !admission.admit(descriptor_bytes,impl_->limits.max_metadata_bytes))
        throw std::length_error("retained property owner budget exceeded");
    if (!value.event_state) value.event_state = std::make_shared<LayerEventHolder>();
    const auto event_bytes=value.event_state->payload_bytes();
    const auto animation_bytes=value.animation_state ? value.animation_state->metadata_bytes() : 0;
    const auto* event=value.event_state.get();
    const auto* animation=value.animation_state.get();
    const auto fits_candidate=[&](std::size_t registry_bytes) {
        const auto maximum=impl_->limits.max_metadata_bytes;
        if (!admission.fits(descriptor_bytes,maximum)) return false;
        auto remaining=maximum-admission.value.total_metadata_bytes-descriptor_bytes;
        if (!admission.exact || !impl_->retains_event(event)) {
            if (event_bytes>remaining) return false;
            remaining-=event_bytes;
        }
        if (animation && (!admission.exact || !impl_->retains_animation(animation))) {
            if (animation_bytes>remaining) return false;
            remaining-=animation_bytes;
        }
        return registry_bytes<=remaining;
    };
    const auto admit_candidate=[&](std::size_t registry_bytes) {
        if (fits_candidate(registry_bytes)) return true;
        if (!admission.exact) admission.refresh();
        return fits_candidate(registry_bytes);
    };
    if (!admit_candidate(0))
        throw std::length_error("property event metadata exceeds its retained owner budget");
    if (impl_->next_id == std::numeric_limits<LayerPropertyOwnerId>::max())
        throw std::length_error("property identity exhausted");
    auto data = std::make_shared<LayerPropertyView::Data>();
    data->authority = impl_->authority;
    data->id = impl_->next_id;
    data->value = std::make_shared<const LayerPropertyValue>(std::move(value));
    data->value_bytes=value_bytes;
    impl_->owners.erase(std::remove_if(impl_->owners.begin(), impl_->owners.end(),
        [](const auto& owner) { return owner.expired(); }), impl_->owners.end());
    if (impl_->owners.size() == impl_->owners.capacity()) {
        const auto capacity = impl_->owners.capacity();
        const auto proposed = capacity == 0 ? std::size_t(1)
            : std::min(impl_->limits.max_owners, multiply(capacity, 2));
        const auto registry_bytes = multiply(proposed, sizeof(impl_->owners.front()));
        // reserve may temporarily retain the old vector allocation as well.
        if (!admit_candidate(registry_bytes))
            throw std::length_error("property registry preparation budget exceeded");
        // Registry capacity is read afresh by every admission; a failed growth
        // cannot leave a stale descriptor-capacity receipt.
        impl_->owners.reserve(proposed);
        if (impl_->owners.capacity() > impl_->limits.max_owners
            || !admit_candidate(multiply(impl_->owners.capacity(), sizeof(impl_->owners.front()))))
            throw std::length_error("property registry allocation exceeds its bounded capacity");
    }
    impl_->owners.push_back(data);
    data->account();
    impl_->authority->include_event(event_bytes);
    if (animation) impl_->authority->owner_budget.valid = false;
    ++impl_->next_id;
    impl_->authority->revise_owned_values();
    LayerPropertyView view; view.data_ = std::move(data); return view;
}
LayerPropertyView LayerPropertyOwners::copy_property(const LayerPropertyView& source) {
    return copy_property_impl(source, {});
}
LayerPropertyView LayerPropertyOwners::copy_emote_property(const LayerPropertyView& source,
        const std::function<std::shared_ptr<EmoteSurface>()>& clone_surface) {
    if (!clone_surface || !source.valid() || !source.value_readonly()->emote_surface)
        throw std::logic_error("E-mote property copy requires its actual Surface clone consumer");
    return copy_property_impl(source, clone_surface);
}
bool LayerPropertyOwners::has_live_emote_payload() const noexcept {
    for (const auto& weak : impl_->owners) if (const auto owner = weak.lock())
        if (owner->value->emote_surface) return true;
    return false;
}
LayerPropertyView LayerPropertyOwners::copy_property_impl(const LayerPropertyView& source,
        const std::function<std::shared_ptr<EmoteSurface>()>& clone_surface) {
    // Bank selection can have changed before this call, even on failed copies.
    impl_->authority->revise_owned_values();
    if (!owns(source)) throw std::invalid_argument("property copy requires this generation's owner");
    // Scalar/resource descriptor copies precede the six ordered owning target
    // copies. Merely reading a view or projecting a Scene never takes this path.
    auto value = source.snapshot();
    if (value.emote_surface && !clone_surface)
        throw std::logic_error("E-mote property requires its actual layer Clone consumer");
    if (!value.emote_surface && clone_surface)
        throw std::logic_error("ordinary property cannot adopt an E-mote clone");
    if(value.node.matrix_cache)value.node.matrix_cache=std::make_shared<LayerMatrixCache>(value.node.matrix_cache->read());
    if(value.node.ordinary_cache)value.node.ordinary_cache=std::make_shared<OrdinaryLayerCacheOwner>(*value.node.ordinary_cache);
    if(value.node.ordinary_mask_transition)value.node.ordinary_mask_transition=std::make_shared<OrdinaryMaskTransitionOwner>(*value.node.ordinary_mask_transition);
    value.event_state = value.event_state->clone();
    if (value.animation_state) value.animation_state=value.animation_state->clone();
    if (clone_surface) {
        // The actual layer first copies its base/property and owning targets,
        // then clones the Surface. A target-copy failure must not call Player.
        auto replacement=clone_surface();
        if (!replacement || replacement==value.emote_surface)
            throw std::logic_error("E-mote property copy requires an independent Surface");
        value.node.kind = SceneNodeKind::emote_pending;
        value.node.bounds.width = replacement->width();
        value.node.bounds.height = replacement->height();
        value.node.source_owner.reset();
        value.node.image.reset();
        value.node.surface_layer_use.reset();
        value.node.ordinary_cache.reset();
        value.surface = {};
        value.cache = {};
        value.emote_surface=std::move(replacement);
        value.emote_output_published=false;
    }
    auto result = create(std::move(value));
    result.group_lease_ = source.group_lease_;
    return result;
}
LayerPropertyEdit LayerPropertyOwners::prepare(std::vector<LayerPropertyWrite> writes) const {
    return prepare_impl(std::move(writes),EmoteEdit::ordinary);
}
LayerPropertyEdit LayerPropertyOwners::prepare_emote_display(LayerPropertyWrite write) const {
    if (!owns(write.owner) || !write.value.emote_surface || !write.value.emote_output_published
        || write.value.emote_surface!=write.owner.value_readonly()->emote_surface
        || write.value.node.source_owner!=write.value.emote_surface->source()
        || !write.value.node.source_owner)
        throw std::logic_error("E-mote frame publication requires its actual completed Surface output");
    std::vector<LayerPropertyWrite> writes;
    writes.push_back(std::move(write));
    return prepare_impl(std::move(writes),EmoteEdit::display);
}
LayerPropertyEdit LayerPropertyOwners::attach_restored_emote(std::vector<LayerPropertyWrite> writes) const {
    return prepare_impl(std::move(writes),EmoteEdit::restore);
}
LayerPropertyEdit LayerPropertyOwners::attach_restored_animation(std::vector<LayerPropertyWrite> writes) const {
    return prepare_impl(std::move(writes),EmoteEdit::restore_animation);
}
LayerPropertyEdit LayerPropertyOwners::prepare_impl(std::vector<LayerPropertyWrite> writes,
        EmoteEdit kind) const {
    Impl::Admission admission(*impl_);
    if (writes.size() > impl_->limits.max_owners || writes.size() > admission.value.owner_count)
        throw std::length_error("property publication exceeds its owned target count");
    const auto minimum = add(sizeof(LayerPropertyEdit::Data),
        multiply(writes.size(), sizeof(LayerPropertyEdit::Data::Write)));
    if (!admission.admit(minimum,impl_->limits.max_metadata_bytes))
        throw std::length_error("property publication preparation budget exceeded");
    auto data = std::make_unique<LayerPropertyEdit::Data>();
    data->authority = impl_->authority;
    data->writes.reserve(writes.size());
    std::set<LayerPropertyOwnerId> visited;
    std::size_t reserved = sizeof(LayerPropertyEdit::Data);
    reserved = add(reserved, multiply(data->writes.capacity(), sizeof(LayerPropertyEdit::Data::Write)));
    if (data->writes.capacity() > impl_->limits.max_owners
        || !admission.admit(reserved,impl_->limits.max_metadata_bytes))
        throw std::length_error("property publication allocation exceeds its bounded capacity");
    std::size_t retired = reserved;
    for (auto& write : writes) {
        if (!owns(write.owner)) throw std::invalid_argument("property update requires this generation's owner");
        if (!visited.insert(write.owner.identity()).second)
            throw std::invalid_argument("duplicate property owner in one publication");
        if (write.owner.revision() == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("property revision exhausted");
        const auto& before=*write.owner.data_->value;
        validate(write.value,kind != EmoteEdit::restore && before.node.kind == SceneNodeKind::emote_pending
            && !before.emote_surface);
        if (write.value.event_state != write.owner.data_->value->event_state)
            throw std::invalid_argument("property publication cannot replace its event cell");
        if (kind == EmoteEdit::restore_animation) {
            if (before.animation_state || !write.value.animation_state || before.emote_surface
                    || write.value.emote_surface || !before.group_backlink.expired())
                throw std::invalid_argument("Animation restore requires an unbound imported property");
        } else if (write.value.animation_state != write.owner.data_->value->animation_state)
            throw std::invalid_argument("property publication cannot replace its animation cell");
        if (kind == EmoteEdit::restore) {
            if (before.emote_surface || !write.value.emote_surface || before.animation_state
                    || !before.group_backlink.expired())
                throw std::invalid_argument("E-mote restore requires an unbound imported property");
        } else if (write.value.emote_surface!=before.emote_surface)
            throw std::invalid_argument("property publication cannot replace its E-mote Surface owner");
        if (before.emote_surface && kind == EmoteEdit::ordinary
            && (write.value.emote_output_published!=before.emote_output_published
                || write.value.node.source_owner!=before.node.source_owner
                || write.value.node.image!=before.node.image))
            throw std::invalid_argument("E-mote output publication requires its actual Display consumer");
        retired = add(retired, write.owner.data_->value_bytes);
        const auto value_bytes=bytes(write.value);
        reserved = add(reserved, value_bytes);
        if (!admission.admit(reserved,impl_->limits.max_metadata_bytes))
            throw std::length_error("property publication preparation budget exceeded");
        auto value = std::make_shared<const LayerPropertyValue>(std::move(write.value));
        data->writes.push_back({std::move(write.owner), 0, std::move(value),value_bytes});
        data->writes.back().revision = data->writes.back().owner.revision();
    }
    if (!admission.admit(reserved,impl_->limits.max_metadata_bytes))
        throw std::length_error("property publication preparation budget exceeded");
    impl_->authority->reserved_metadata = add(impl_->authority->reserved_metadata, reserved);
    data->reserved_metadata = reserved;
    data->retired_metadata = retired;
    LayerPropertyEdit edit; edit.data_ = std::move(data); return edit;
}
bool LayerPropertyOwners::can_commit(const LayerPropertyEdit& edit) const noexcept {
    if (!edit.data_ || edit.data_->committed || edit.data_->authority != impl_->authority) return false;
    for (const auto& write : edit.data_->writes)
        if (!owns(write.owner) || write.owner.revision() != write.revision) return false;
    // Another module may have prepared callback edits on these same retained
    // cells after this geometry preparation. Include their actual peak now.
    try {
        if (!metadata_within_budget(impl_->limits.max_metadata_bytes)) return false;
    } catch (const std::exception&) { return false; }
    return true;
}
bool LayerPropertyOwners::commit(LayerPropertyEdit&& edit) noexcept {
    if (!can_commit(edit)) return false;
    if (!edit.data_->writes.empty()) impl_->authority->revise_owned_values();
    for (auto& write : edit.data_->writes) {
        auto& owner=*write.owner.data_;
        if (write.value_bytes>=owner.value_bytes)
            impl_->authority->live_value_bytes.fetch_add(write.value_bytes-owner.value_bytes,std::memory_order_relaxed);
        else impl_->authority->live_value_bytes.fetch_sub(owner.value_bytes-write.value_bytes,std::memory_order_relaxed);
        if (owner.value->animation_state != write.value->animation_state)
            impl_->authority->owner_budget.valid = false;
        if (owner.text_glyph) impl_->authority->revise_glyphs();
        owner.value.swap(write.value);
        std::swap(owner.value_bytes,write.value_bytes);
        ++owner.revision;
    }
    impl_->authority->reserved_metadata -= edit.data_->reserved_metadata;
    impl_->authority->reserved_metadata += edit.data_->retired_metadata;
    edit.data_->reserved_metadata = edit.data_->retired_metadata;
    edit.data_->committed = true;
    return true;
}
LayerPropertyEdit LayerPropertyOwners::stage_rollback() const {
    auto data = std::make_unique<LayerPropertyEdit::Data>();
    data->authority = impl_->authority;
    data->writes.reserve(impl_->owners.size());
    for (const auto& reference : impl_->owners) if (auto cell = reference.lock()) {
        LayerPropertyView owner;
        owner.data_ = std::move(cell);
        data->writes.push_back({owner, owner.revision(), owner.data_->value, owner.data_->value_bytes});
    }
    LayerPropertyEdit result;
    result.data_ = std::move(data);
    return result;
}
void LayerPropertyOwners::rollback(LayerPropertyEdit&& state) noexcept {
    if (!state.data_ || state.data_->authority != impl_->authority || state.data_->committed) std::terminate();
    impl_->authority->revise_owned_values();
    impl_->authority->owner_budget.valid = false;
    for (auto& write : state.data_->writes) {
        auto& owner = *write.owner.data_;
        if (write.value_bytes >= owner.value_bytes)
            impl_->authority->live_value_bytes.fetch_add(write.value_bytes - owner.value_bytes, std::memory_order_relaxed);
        else impl_->authority->live_value_bytes.fetch_sub(owner.value_bytes - write.value_bytes, std::memory_order_relaxed);
        if (owner.text_glyph) impl_->authority->revise_glyphs();
        owner.value.swap(write.value);
        std::swap(owner.value_bytes, write.value_bytes);
        owner.revision = write.revision;
    }
    state.data_->committed = true;
}
LayerPropertyBanks::LayerPropertyBanks(LayerPropertyView initial, bool current_only)
    : properties_{std::move(initial), {}}, current_only_(current_only) {
    if (!properties_[0].valid()) throw std::invalid_argument("property banks require an actual initial owner");
}
LayerPropertyBanks LayerPropertyBanks::from_aliases(LayerPropertyView current,
        LayerPropertyView next, bool current_only) {
    if (!current.valid() || !next.valid())
        throw std::invalid_argument("isolated property banks require both actual aliases");
    LayerPropertyBanks result(std::move(current),current_only);
    if (!result.properties_[0].same_owner(next)) {
        result.properties_[1]=std::move(next); result.next_=1;
    }
    // current_only governs writable selection; readonly NEXT remains its real
    // existing bank, even when the imported wrapper never forks on writes.
    return result;
}
bool LayerPropertyBanks::has_external_leases() const noexcept {
    for (unsigned i=0;i<properties_.size();++i) {
        const auto& view=properties_[i];
        if (!view.valid()) continue;
        std::size_t internal=0;
        for (const auto& other:properties_) if (view.same_owner(other)) ++internal;
        if (view.lease_count()>internal) return true;
    }
    return false;
}
LayerPropertyView LayerPropertyBanks::current() const noexcept { return properties_[current_]; }
LayerPropertyView LayerPropertyBanks::next_readonly() const noexcept { return properties_[next_]; }
bool LayerPropertyBanks::distinct() const noexcept { return current_ != next_; }
bool LayerPropertyBanks::current_only() const noexcept { return current_only_; }
LayerPropertyView LayerPropertyBanks::next_writable(LayerPropertyOwners& owners) {
    return next_writable(owners, [&owners](const LayerPropertyView& source) {
        return owners.copy_property(source);
    });
}
LayerPropertyView LayerPropertyBanks::publish_next() noexcept {
    LayerPropertyView retired;
    if (current_ != next_) {
        retired = std::move(properties_[current_]);
        current_ = next_;
    }
    return retired;
}
} // namespace selenis
