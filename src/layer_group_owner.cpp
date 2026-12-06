// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/layer_group_owner.hpp"
#include "selenis/layer_matrix_cache.hpp"
#include "selenis/layer_gpu_owner.hpp"
#include "selenis/surface_source_owner.hpp"
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>

namespace selenis {
namespace {
SceneNodeId take_id(SceneNodeId& next) {
    if (!next || next == std::numeric_limits<SceneNodeId>::max())
        throw std::length_error("layer projection identity exhausted");
    return next++;
}
LayerPropertyValue default_group(const std::shared_ptr<LayerGroupOwner>& owner) {
    LayerPropertyValue value;
    value.node.kind = SceneNodeKind::group;
    value.surface.availability = LayerSurfaceAvailability::absent;
    value.cache.availability = LayerSurfaceAvailability::absent;
    value.group_backlink = owner;
    return value;
}
void validate_alias(const LayerSurfaceAlias& alias) {
    switch (alias.availability) {
    case LayerSurfaceAvailability::unsupported:
    case LayerSurfaceAvailability::absent:
        if (alias.image || alias.source_owner)
            throw std::invalid_argument("unavailable intermediate retains a surface");
        return;
    case LayerSurfaceAvailability::available:
        if (bool(alias.image)==bool(alias.source_owner))
            throw std::invalid_argument("materialized intermediate must select an immutable alias or actual live source");
        if (alias.source_owner&&alias.source_owner->format()==SurfaceSourceFormat::gray8)
            throw std::logic_error("gray intermediate source queries are unsupported");
        return;
    }
    throw std::invalid_argument("unknown intermediate surface availability");
}
using GroupGpuLayers = std::array<std::shared_ptr<LayerGpuOwner>, 2>;
struct GroupGpuSnapshot {
    GroupGpuLayers receivers;
    std::array<LayerPropertyView,2> properties;
    std::array<std::uint64_t,2> revisions{};
};
GroupGpuSnapshot capture_gpu_sources(const GroupGpuLayers& receivers) {
    GroupGpuSnapshot snapshot;snapshot.receivers=receivers;
    for(unsigned phase=0;phase<2;++phase) if(receivers[phase]) {
        snapshot.properties[phase]=receivers[phase]->property(false);
        snapshot.revisions[phase]=snapshot.properties[phase].revision();
    }
    return snapshot;
}
bool gpu_sources_current(const GroupGpuSnapshot& snapshot,const GroupGpuLayers& receivers) noexcept {
    if(snapshot.receivers!=receivers)return false;
    for(unsigned phase=0;phase<2;++phase) if(receivers[phase]) {
        const auto selected=receivers[phase]->property(false);
        if(!selected.same_owner(snapshot.properties[phase])
            || selected.revision()!=snapshot.revisions[phase])return false;
    }
    return true;
}
struct GroupGpuEdit {
    GroupGpuLayers candidate;
    LayerPropertyEdit properties;
    bool writes = false;
};
LayerPropertyValue gpu_surface_value(const LayerPropertyView& view, const LayerSurfaceAlias& alias) {
    auto value = view.snapshot();
    if (alias.availability == LayerSurfaceAvailability::available) {
        if (!alias.source_owner || alias.image)
            throw std::logic_error("actual GPU intermediate requires the completed Source owner");
        return prepare_layer_property_surface(std::move(value), alias.source_owner);
    }
    value.surface = {LayerSurfaceAvailability::absent,{},{}};
    value.cache = {LayerSurfaceAvailability::absent,{},{}};
    value.node.kind = SceneNodeKind::group;
    value.node.image.reset(); value.node.surface_layer_use.reset(); value.node.source_owner.reset();
    value.node.bounds = {0,0,0,0}; value.node.source.reset(); value.node.source_rectangle.reset();
    value.node.ordinary_mask.reset();
    return value;
}
void prepare_gpu_writes(GroupGpuEdit& edit, const LayerGroupFactory& factory,
        const std::array<std::optional<LayerSurfaceAlias>,2>& surfaces) {
    std::vector<LayerPropertyWrite> writes;
    for (unsigned phase = 0; phase != 2; ++phase) {
        if (!surfaces[phase] || !edit.candidate[phase]) continue;
        const auto view = edit.candidate[phase]->property(false);
        if (phase && edit.candidate[phase] == edit.candidate[0] && surfaces[0]) continue;
        writes.push_back({view, gpu_surface_value(view, *surfaces[phase])});
    }
    if (!writes.empty()) { edit.properties = factory.properties->prepare(std::move(writes)); edit.writes = true; }
}
GroupGpuEdit prepare_gpu_bindings(const LayerGroupFactory& factory,
        const GroupGpuLayers& previous, const LayerGroupMetadata& before, LayerGroupMetadata& after) {
    GroupGpuEdit edit; edit.candidate = previous;
    if (!factory.gpu_renderer) return edit;
    if (!after.intermediate_enabled) {
        edit.candidate = {};
        after.current_intermediate = after.next_intermediate = {LayerSurfaceAvailability::absent,{},{}};
        return edit;
    }
    if (after.wrapped) throw std::logic_error("wrapped Group cannot create an intermediate GPU receiver");
    bool created = false;
    if (!edit.candidate[0]) {
        edit.candidate[0] = LayerGpuOwner::create(factory.properties, factory.gpu_renderer);
        edit.candidate[1] = edit.candidate[0]; created = true;
        // An existing pair of completed producer outputs requires independent
        // fresh receivers when the two phases own different actual Sources.
        if (after.current_intermediate.availability == LayerSurfaceAvailability::available
            && after.next_intermediate.availability == LayerSurfaceAvailability::available
            && after.current_intermediate.source_owner != after.next_intermediate.source_owner)
            edit.candidate[1] = LayerGpuOwner::create(factory.properties, factory.gpu_renderer);
        else if (after.current_intermediate.availability == LayerSurfaceAvailability::available)
            after.next_intermediate = after.current_intermediate;
        else if (after.next_intermediate.availability == LayerSurfaceAvailability::available)
            after.current_intermediate = after.next_intermediate;
        else after.current_intermediate = after.next_intermediate = {LayerSurfaceAvailability::absent,{},{}};
    }
    const bool format_changed = before.intermediate_enabled
        && before.intermediate_format != after.intermediate_format;
    if (format_changed)
        after.current_intermediate = after.next_intermediate = {LayerSurfaceAvailability::absent,{},{}};
    if (created || format_changed)
        prepare_gpu_writes(edit, factory, {after.current_intermediate, after.next_intermediate});
    return edit;
}
bool gpu_edit_current(const GroupGpuEdit& edit, const LayerGroupFactory& factory) noexcept {
    return !edit.writes || factory.properties->can_commit(edit.properties);
}
void publish_gpu_edit(GroupGpuEdit& edit, const LayerGroupFactory& factory, GroupGpuLayers& destination) noexcept {
    if (edit.writes && !factory.properties->commit(std::move(edit.properties))) std::terminate();
    destination.swap(edit.candidate); // Old actual receivers survive in the enclosing retirement token.
}
struct BindingValidationScratch {
    std::array<std::shared_ptr<LayerOwnedChild>,8192> queue{};
    std::array<const void*,8192> seen{};
    std::size_t queued=0,seen_count=0;
};
template<class Roots> void validate_edges(const void* receiver,Roots roots) {
    BindingValidationScratch scratch;
    const auto enqueue=[&](std::shared_ptr<LayerOwnedChild> child) {
        if (scratch.queued==scratch.queue.size())
            throw std::length_error("group owner binding traversal exceeds budget");
        scratch.queue[scratch.queued++]=std::move(child);
    };
    roots(enqueue);
    for (std::size_t index=0;index<scratch.queued;++index) {
        const auto value=scratch.queue[index];
        if (value->identity()==receiver) throw std::logic_error("cyclic group owner binding is unsupported");
        bool visited=false;
        for (std::size_t old=0;old<scratch.seen_count;++old)
            if (scratch.seen[old]==value->identity()) { visited=true;break; }
        if (visited) continue;
        scratch.seen[scratch.seen_count++]=value->identity();
        for (bool next:{false,true}) {
            const auto property=value->property(next);
            if (property.valid()) if (auto group=property.group_backlink())
                if (group->identity()!=value->identity()) enqueue(std::move(group));
        }
        if (const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(value))
            for (bool next:{false,true}) for (const auto& entry:group->named_children(next)) enqueue(entry.second);
    }
}
void validate_children(const void* receiver,const LayerGroupOwner::Children& children) {
    if (children.size()>Scene::maximum_checkpoint_nodes)
        throw std::length_error("group child membership budget exceeded");
    validate_edges(receiver,[&](const auto& enqueue) {
        for (const auto& entry:children) {
            if (entry.first.size()>1024 || entry.first.find('\0')!=entry.first.npos || !entry.second)
                throw std::invalid_argument("invalid prepared group child membership");
            enqueue(entry.second);
        }
    });
}
void validate_property_groups(const void* receiver,const LayerPropertyBanks& properties) {
    validate_edges(receiver,[&](const auto& enqueue) {
        for (const auto& property:{properties.current(),properties.next_readonly()})
            if (property.valid()) if (auto group=property.group_backlink())
                if (group->identity()!=receiver) enqueue(std::move(group));
    });
}
}
LayerPropertyChild::LayerPropertyChild(LayerPropertyBanks banks, LayerLeafInteraction interaction)
    : banks_(std::move(banks)), interaction_(std::move(interaction)) {}
std::shared_ptr<LayerOwnedChild> LayerOwnedChild::clone_owner(bool) const {
    throw std::logic_error("this layer owner has no supported actual clone factory");
}
void LayerOwnedChild::execute(const LayerChildExecutionContext&) const {
    throw std::logic_error("this layer owner has no supported actual Execute consumer");
}
std::optional<float> layer_display_alpha(const LayerPropertyValue& value, LayerDisplayContext context) {
    if (!std::isfinite(context.alpha))
        throw std::invalid_argument("Display incoming alpha must be finite");
    if (!layer_transform_active(value.transform) || !value.node.properties.transform_active
        || !value.node.properties.visible) return {};
    const float opacity=static_cast<float>(value.node.properties.opacity);
    const float alpha=context.alpha*opacity;
    if (!std::isfinite(alpha))
        throw std::invalid_argument("Display effective alpha must be finite");
    if (alpha < 0x1p-23f) return {};
    return alpha;
}
void LayerOwnedChild::display_project(Scene&, SceneNodeId, SceneNodeId&, bool,
                                     LayerDisplayContext) const {
    throw std::logic_error("this layer owner has no supported actual Display projection");
}
const void* LayerPropertyChild::identity() const noexcept { return this; }
LayerPropertyView LayerPropertyChild::property(bool pending) const {
    return pending ? banks_.next_readonly() : banks_.current();
}
LayerPropertyBanks& LayerPropertyChild::banks() noexcept { return banks_; }
const LayerLeafInteraction& LayerPropertyChild::interaction() const noexcept { return interaction_; }
void LayerPropertyChild::execute(const LayerChildExecutionContext& context) const {
    // Animation's frame map retains the actual display object; its Execute
    // always selects that object's CURRENT property, not the wrapper's NEXT.
    const auto selected = banks_.current();
    if (!selected.valid()) throw std::logic_error("frame Execute has no current property");
    const auto value = selected.snapshot();
    if (!layer_transform_active(value.transform) || !value.node.properties.transform_active) return;
    const auto forward=compose_affine(context.incoming,value.node.properties.transform);
    if (value.node.matrix_cache) value.node.matrix_cache->update(forward);
    if (!value.node.properties.visible) return;
    if (!context.consume_leaf)
        throw std::logic_error("frame Execute requires the embedding's actual input consumer");
    context.consume_leaf(selected, interaction_, forward,
        context.alpha * static_cast<float>(value.node.properties.opacity));
}
void LayerPropertyChild::project(Scene& destination, SceneNodeId parent,
                                 SceneNodeId& next_id, bool pending) const {
    auto view = property(pending);
    if (!view.valid()) throw std::logic_error("selected child property is empty after failed fork");
    destination.create(take_id(next_id), view.snapshot().node, parent);
}
void LayerPropertyChild::display_project(Scene& destination, SceneNodeId parent,
        SceneNodeId& next_id, bool pending, LayerDisplayContext context) const {
    const auto view=property(pending);
    if (!view.valid()) throw std::logic_error("selected child property is empty after failed fork");
    auto node=view.snapshot().node;
    if (!layer_display_alpha(*view.value_readonly(),context)) {
        node.properties.visible=false;
        node.properties.transform_active=false;
    }
    destination.create(take_id(next_id),std::move(node),parent);
}
LayerGroupOwner::LayerGroupOwner(LayerGroupFactory factory) : factory_(std::move(factory)) {
    if (!factory_.properties || !factory_.renderer || !factory_.default_charset)
        throw std::invalid_argument("group factory requires real property/renderer/default-charset owners");
    metadata_.charset = factory_.default_charset();
    metadata_.current_intermediate.availability = LayerSurfaceAvailability::absent;
    metadata_.next_intermediate.availability = LayerSurfaceAvailability::absent;
}
LayerGroupOwner::~LayerGroupOwner() = default;
struct LayerGroupSurfaceEdit::Data {
    std::shared_ptr<const LayerGroupOwner> owner;
    LayerPropertyView current, next;
    LayerPropertyEdit properties;
    bool committed = false;
};
LayerGroupSurfaceEdit::LayerGroupSurfaceEdit() = default;
LayerGroupSurfaceEdit::~LayerGroupSurfaceEdit() = default;
LayerGroupSurfaceEdit::LayerGroupSurfaceEdit(LayerGroupSurfaceEdit&&) noexcept = default;
LayerGroupSurfaceEdit& LayerGroupSurfaceEdit::operator=(LayerGroupSurfaceEdit&&) noexcept = default;
const LayerPropertyValue* LayerGroupSurfaceEdit::candidate(bool pending) const noexcept {
    return data_ && !data_->committed
        ? data_->properties.candidate(pending ? data_->next : data_->current) : nullptr;
}
bool LayerGroupSurfaceEdit::committed() const noexcept { return data_ && data_->committed; }
void LayerGroupSurfaceEdit::retire() noexcept { data_.reset(); }
std::size_t LayerGroupSurfaceEdit::declared_metadata_bytes() const noexcept {
    // PropertyOwner stats already account the inner prepared/retired values.
    return data_ ? sizeof(Data) : 0;
}
struct LayerGroupPublication::Data {
    std::shared_ptr<const LayerGroupOwner> owner;
    std::uint64_t revision = 0;
    LayerPropertyView current, next, retired_property;
    LayerGroupOwner::Children retired_children;
    std::size_t retired_children_bytes = 0;
    LayerSurfaceAlias retired_intermediate,selected_intermediate,retired_metadata_intermediate;
    GroupGpuSnapshot gpu_sources;
    std::shared_ptr<LayerGpuOwner> retired_gpu;
    bool committed = false;
};
LayerGroupPublication::LayerGroupPublication() = default;
LayerGroupPublication::~LayerGroupPublication() = default;
LayerGroupPublication::LayerGroupPublication(LayerGroupPublication&&) noexcept = default;
LayerGroupPublication& LayerGroupPublication::operator=(LayerGroupPublication&&) noexcept = default;
bool LayerGroupPublication::committed() const noexcept { return data_ && data_->committed; }
void LayerGroupPublication::retire() noexcept { data_.reset(); }
std::size_t LayerGroupPublication::declared_metadata_bytes() const noexcept {
    return data_ ? sizeof(Data) + data_->retired_children_bytes
        + (data_->retired_gpu ? sizeof(LayerGpuOwner) : 0) : 0;
}
struct LayerGroupWarmEdit::Data {
    std::shared_ptr<const LayerGroupOwner> owner;
    std::uint64_t revision=0;
    std::array<LayerSurfaceAlias,2> previous,candidate;
    GroupGpuSnapshot gpu_sources;
    GroupGpuEdit gpu;
    bool committed=false;
};
LayerGroupWarmEdit::LayerGroupWarmEdit()=default;
LayerGroupWarmEdit::~LayerGroupWarmEdit()=default;
LayerGroupWarmEdit::LayerGroupWarmEdit(LayerGroupWarmEdit&&) noexcept=default;
LayerGroupWarmEdit& LayerGroupWarmEdit::operator=(LayerGroupWarmEdit&&) noexcept=default;
std::size_t LayerGroupWarmEdit::preparation_metadata_bytes() noexcept {
    // At most two old/new receivers can be retained alongside the property
    // authority's independently charged prepared values. Conservative peak.
    return sizeof(Data) + 2 * sizeof(LayerGpuOwner);
}
const LayerSurfaceAlias* LayerGroupWarmEdit::candidate(bool pending) const noexcept {
    return data_ ? &data_->candidate[pending ? 1 : 0] : nullptr;
}
const LayerSurfaceAlias* LayerGroupWarmEdit::previous(bool pending) const noexcept {
    return data_ ? &data_->previous[pending ? 1 : 0] : nullptr;
}
bool LayerGroupWarmEdit::committed() const noexcept { return data_ && data_->committed; }
void LayerGroupWarmEdit::retire() noexcept { data_.reset(); }
void LayerGroupOwner::touch() {
    if (revision_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("group publication revision exhausted");
    ++revision_;
}
std::shared_ptr<LayerGroupOwner> LayerGroupOwner::create(LayerGroupFactory factory) {
    auto owner = std::shared_ptr<LayerGroupOwner>(new LayerGroupOwner(std::move(factory)));
    owner->properties_ = std::make_unique<LayerPropertyBanks>(
        owner->factory_.properties->create(default_group(owner)));
    return owner;
}
std::shared_ptr<LayerGroupOwner> LayerGroupOwner::clone(bool copy_state) const {
    auto result = create(factory_);
    if (copy_state) result->assign_from(*this);
    return result;
}
std::shared_ptr<LayerOwnedChild> LayerGroupOwner::clone_owner(bool copy_state) const { return clone(copy_state); }
struct LayerGroupAssignEdit::Data {
    std::shared_ptr<LayerGroupOwner> owner;
    std::shared_ptr<const LayerGroupOwner> source;
    std::uint64_t revision=0,source_revision=0;
    std::unique_ptr<LayerPropertyBanks> properties;
    std::array<LayerGroupOwner::Children,2> children;
    LayerGroupMetadata metadata;
    std::shared_ptr<LayerRendererOwner> renderer;
    std::shared_ptr<LayerGpuResetServices> gpu_renderer;
    GroupGpuLayers intermediate_layers;
    GroupGpuSnapshot owner_gpu_sources,source_gpu_sources;
    unsigned current=0,next=0;
    bool self=false,committed=false;
};
LayerGroupAssignEdit::LayerGroupAssignEdit()=default;
LayerGroupAssignEdit::~LayerGroupAssignEdit()=default;
LayerGroupAssignEdit::LayerGroupAssignEdit(LayerGroupAssignEdit&&) noexcept=default;
LayerGroupAssignEdit& LayerGroupAssignEdit::operator=(LayerGroupAssignEdit&&) noexcept=default;
LayerPropertyView LayerGroupAssignEdit::candidate(bool next) const noexcept {
    if(!data_ || !data_->properties)return {};
    return next?data_->properties->next_readonly():data_->properties->current();
}
void LayerGroupAssignEdit::retire() noexcept {data_.reset();}
std::size_t LayerGroupAssignEdit::declared_metadata_bytes() const {
    if(!data_)return 0;
    const auto maps=LayerGroupOwner::declared_membership_bytes(data_->children[0],data_->children[1]);
    if(maps>std::numeric_limits<std::size_t>::max()-sizeof(Data)-sizeof(LayerPropertyBanks))
        throw std::length_error("Group assignment token metadata overflow");
    const auto gpu_count=std::size_t(bool(data_->intermediate_layers[0]))
        +std::size_t(data_->intermediate_layers[1] && data_->intermediate_layers[1]!=data_->intermediate_layers[0]);
    const auto gpu_bytes=gpu_count*sizeof(LayerGpuOwner);
    if(gpu_bytes>std::numeric_limits<std::size_t>::max()-sizeof(Data)-sizeof(LayerPropertyBanks)-maps)
        throw std::length_error("Group assignment retained GPU metadata overflow");
    return sizeof(Data)+sizeof(LayerPropertyBanks)+maps+gpu_bytes;
}
LayerGroupAssignEdit LayerGroupOwner::prepare_assignment(const LayerGroupOwner& source) {
    if(factory_.properties!=source.factory_.properties)
        throw std::logic_error("group assignment across restored property generations is unsupported");
    if(revision_==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("Group assignment revision exhausted");
    validate_children(identity(),source.child_banks_[0]);
    validate_children(identity(),source.child_banks_[1]);
    validate_property_groups(identity(),*source.properties_);
    auto data=std::make_unique<LayerGroupAssignEdit::Data>();
    data->owner=shared_from_this();data->source=source.shared_from_this();
    data->revision=revision_;data->source_revision=source.revision_;data->self=this==&source;
    data->properties=std::make_unique<LayerPropertyBanks>(*source.properties_);
    for(auto& selected:data->properties->properties_) if(selected.valid()) {
        auto group=selected.group_backlink();selected.group_lease_=group.get()==this?nullptr:std::move(group);
    }
    data->children=source.child_banks_;data->metadata=source.metadata();data->renderer=source.factory_.renderer;
    data->gpu_renderer=source.factory_.gpu_renderer;data->intermediate_layers=source.intermediate_layers_;
    data->owner_gpu_sources=capture_gpu_sources(intermediate_layers_);
    data->source_gpu_sources=capture_gpu_sources(source.intermediate_layers_);
    data->current=source.current_children_;data->next=source.next_children_;
    LayerGroupAssignEdit result;result.data_=std::move(data);return result;
}
bool LayerGroupOwner::can_commit_assignment(const LayerGroupAssignEdit& edit) const noexcept {
    return edit.data_ && !edit.data_->committed && edit.data_->owner.get()==this
        && edit.data_->revision==revision_ && edit.data_->source
        && edit.data_->source_revision==edit.data_->source->revision_
        && gpu_sources_current(edit.data_->owner_gpu_sources,intermediate_layers_)
        && gpu_sources_current(edit.data_->source_gpu_sources,edit.data_->source->intermediate_layers_)
        && revision_!=std::numeric_limits<std::uint64_t>::max();
}
bool LayerGroupOwner::commit_assignment(LayerGroupAssignEdit&& edit) noexcept {
    if(!can_commit_assignment(edit))return false;
    if(!edit.data_->self) {
        properties_.swap(edit.data_->properties);child_banks_.swap(edit.data_->children);
        std::swap(metadata_,edit.data_->metadata);factory_.renderer.swap(edit.data_->renderer);
        factory_.gpu_renderer.swap(edit.data_->gpu_renderer);intermediate_layers_.swap(edit.data_->intermediate_layers);
        std::swap(current_children_,edit.data_->current);std::swap(next_children_,edit.data_->next);++revision_;
    }
    edit.data_->committed=true;return true;
}
void LayerGroupOwner::assign_from(const LayerGroupOwner& source) {
    if(this==&source)return;
    auto edit=prepare_assignment(source);
    if(!commit_assignment(std::move(edit)))throw std::logic_error("Group assignment reservation became stale");
}
const void* LayerGroupOwner::identity() const noexcept { return this; }
LayerPropertyView LayerGroupOwner::property(bool pending) const {
    auto view = pending ? properties_->next_readonly() : properties_->current();
    if (view.valid()) view.group_lease_ = view.group_backlink();
    return view;
}
LayerPropertyView LayerGroupOwner::writable_property() {
    touch();
    auto view = properties_->next_writable(*factory_.properties);
    retain_property_groups();
    if (view.valid()) view.group_lease_ = view.group_backlink();
    return view;
}
LayerPropertyView LayerGroupOwner::clone_property(bool copy_state) {
    const auto original = properties_->current();
    auto view = copy_state ? factory_.properties->copy_property(original)
        : factory_.properties->create(default_group(original.group_backlink()));
    view.group_lease_ = view.group_backlink();
    return view;
}
void LayerGroupOwner::retain_property_groups() {
    for (auto& property : properties_->properties_) if (property.valid()) {
        auto group = property.group_backlink();
        property.group_lease_ = group.get() == this ? nullptr : std::move(group);
    }
}
void LayerGroupOwner::initialize_isolated_aliases(LayerPropertyView current,LayerPropertyView next,
        Children current_members,Children next_members,LayerGroupMetadata metadata,bool shared_membership,
        std::optional<std::array<std::shared_ptr<LayerGpuOwner>,2>> restored_intermediate) {
    if (revision_!=1 || properties_->distinct() || !child_banks_[0].empty() || !child_banks_[1].empty())
        throw std::logic_error("isolated Group initialization requires an unpublished constructor default");
    if (!factory_.properties->owns(current) || !factory_.properties->owns(next))
        throw std::logic_error("isolated Group aliases require the actual property authority");
    for (const auto& selected:{current,next}) {
        const auto* value=selected.value_readonly();
        if (!value || value->node.kind!=SceneNodeKind::group || value->animation_state
            || !value->group_backlink.lock() || !value->event_state)
            throw std::invalid_argument("isolated Group requires actual supported PropertyHolder aliases");
    }
    if (metadata.intermediate_format!=1 && metadata.intermediate_format!=2)
        throw std::invalid_argument("isolated Group intermediate format is outside the supported domain");
    validate_alias(metadata.current_intermediate);validate_alias(metadata.next_intermediate);
    if (shared_membership && current_members!=next_members)
        throw std::invalid_argument("shared imported membership must contain the same named actual owners");
    // All fallible validation/allocation precedes any constructor-state change.
    auto prepared=std::make_unique<LayerPropertyBanks>(
        LayerPropertyBanks::from_aliases(std::move(current),std::move(next)));
    validate_property_groups(identity(),*prepared);
    validate_children(identity(),current_members);validate_children(identity(),next_members);
    for (auto& selected:prepared->properties_) if (selected.valid()) {
        auto backlink=selected.group_backlink();
        selected.group_lease_=backlink.get()==this ? nullptr : std::move(backlink);
    }
    GroupGpuEdit gpu;
    if(restored_intermediate){
        gpu.candidate=*restored_intermediate;
        if(bool(gpu.candidate[0])!=bool(gpu.candidate[1]))
            throw std::invalid_argument("restored intermediate receiver pair is incomplete");
        for(unsigned phase=0;phase<2;++phase)if(const auto& layer=gpu.candidate[phase]){
            if(!metadata.intermediate_enabled || !factory_.gpu_renderer || layer->renderer()!=factory_.gpu_renderer
                || !factory_.properties->owns(layer->property(false)))
                throw std::invalid_argument("restored intermediate uses another actual property/render service");
            const auto actual=layer->property(false).surface();const auto& expected=phase?metadata.next_intermediate:metadata.current_intermediate;
            if(actual.availability!=expected.availability || actual.image!=expected.image || actual.source_owner!=expected.source_owner)
                throw std::invalid_argument("restored intermediate receiver differs from its actual warm Source alias");
        }
        // Preserve the supplied CURRENT/NEXT and cross-wrapper identities.
        // Normal enable/format-change normalization must not rewrite a snapshot.
    }else gpu=prepare_gpu_bindings(factory_, intermediate_layers_, metadata_, metadata);
    if (!gpu_edit_current(gpu, factory_)) throw std::logic_error("isolated Group GPU initialization is stale");
    publish_gpu_edit(gpu, factory_, intermediate_layers_);
    properties_.swap(prepared);
    child_banks_[0].swap(current_members);
    if (!shared_membership) child_banks_[1].swap(next_members);
    current_children_=0;next_children_=shared_membership ? 0 : 1;
    metadata_=std::move(metadata);++revision_;
    // The replaced constructor default was unpublished and had no callbacks,
    // children or warm sources; actual registered removal uses node retirement.
}
struct LayerGroupBindingsEdit::Data {
    std::shared_ptr<const LayerGroupOwner> owner;
    std::uint64_t revision=0;
    LayerPropertyView current,next;
    LayerGroupOwner::Children current_members,next_members;
    LayerGroupMetadata metadata;
    GroupGpuEdit gpu;
    std::optional<LayerPropertyBanks> prior_properties;
    unsigned prior_current = 0, prior_next = 0;
    bool shared=false,committed=false;
};
LayerGroupBindingsEdit::LayerGroupBindingsEdit()=default;
LayerGroupBindingsEdit::~LayerGroupBindingsEdit()=default;
LayerGroupBindingsEdit::LayerGroupBindingsEdit(LayerGroupBindingsEdit&&) noexcept=default;
LayerGroupBindingsEdit& LayerGroupBindingsEdit::operator=(LayerGroupBindingsEdit&&) noexcept=default;
std::size_t LayerGroupBindingsEdit::declared_metadata_bytes() const {
    if (!data_) return 0;
    const auto members=LayerGroupOwner::declared_membership_bytes(data_->current_members,data_->next_members);
    if (members>std::numeric_limits<std::size_t>::max()-sizeof(Data))
        throw std::length_error("Group binding token metadata overflow");
    return sizeof(Data)+members+2*sizeof(LayerGpuOwner);
}
bool LayerGroupBindingsEdit::committed() const noexcept { return data_ && data_->committed; }
void LayerGroupOwner::initialize_prepared_aliases(LayerPropertyView current,LayerPropertyView next,
        Children current_members,Children next_members,LayerGroupMetadata metadata,
        bool shared_membership,const LayerPropertyEdit& prepared_properties) {
    if (revision_!=1 || properties_->distinct() || !child_banks_[0].empty() || !child_banks_[1].empty())
        throw std::logic_error("prepared Group initialization requires its unpublished default");
    if (!factory_.properties->owns(current) || !factory_.properties->owns(next))
        throw std::logic_error("prepared Group aliases belong to another property authority");
    for (const auto& view:{current,next}) {
        const auto* value=prepared_properties.candidate(view);
        if (!value || value->node.kind!=SceneNodeKind::group || value->animation_state
            || value->group_backlink.lock().get()!=this || !value->event_state
            || value->event_state!=view.event_state())
            throw std::logic_error("prepared primary Group has no matching self-backlink/event recipe");
    }
    if (metadata.intermediate_format!=1 && metadata.intermediate_format!=2)
        throw std::invalid_argument("prepared Group intermediate format is unsupported");
    validate_alias(metadata.current_intermediate);validate_alias(metadata.next_intermediate);
    if (shared_membership && current_members!=next_members)
        throw std::invalid_argument("shared prepared Group membership differs between phases");
    auto banks=std::make_unique<LayerPropertyBanks>(LayerPropertyBanks::from_aliases(current,next));
    validate_children(identity(),current_members);validate_children(identity(),next_members);
    // Only canonical SELF aliases are accepted here. Existing actual owners and
    // arbitrary foreign-backlink reconstruction use the separate isolated API.
    auto gpu = prepare_gpu_bindings(factory_, intermediate_layers_, metadata_, metadata);
    if (!gpu_edit_current(gpu, factory_)) throw std::logic_error("prepared Group GPU initialization is stale");
    publish_gpu_edit(gpu, factory_, intermediate_layers_);
    properties_.swap(banks);
    child_banks_[0].swap(current_members);
    if (!shared_membership) child_banks_[1].swap(next_members);
    current_children_=0;next_children_=shared_membership?0:1;
    metadata_=std::move(metadata);++revision_;
}
LayerGroupBindingsEdit LayerGroupOwner::prepare_bindings(Children current,Children next,
        LayerGroupMetadata metadata,bool shared_membership) const {
    if (revision_==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("Group binding revision exhausted");
    if (metadata.intermediate_format!=1 && metadata.intermediate_format!=2)
        throw std::invalid_argument("Group binding format is unsupported");
    validate_alias(metadata.current_intermediate);validate_alias(metadata.next_intermediate);
    if (shared_membership && current!=next)
        throw std::invalid_argument("shared Group binding membership differs");
    validate_children(identity(),current);validate_children(identity(),next);
    auto data=std::make_unique<LayerGroupBindingsEdit::Data>();
    data->owner=shared_from_this();data->revision=revision_;
    data->current=properties_->current();data->next=properties_->next_readonly();
    data->current_members=std::move(current);data->next_members=std::move(next);
    data->gpu = prepare_gpu_bindings(factory_, intermediate_layers_, metadata_, metadata);
    data->metadata=std::move(metadata);data->shared=shared_membership;
    LayerGroupBindingsEdit token;token.data_=std::move(data);return token;
}
bool LayerGroupOwner::can_commit_bindings(const LayerGroupBindingsEdit& token) const noexcept {
    return token.data_ && !token.data_->committed && token.data_->owner.get()==this
        && token.data_->revision==revision_ && revision_!=std::numeric_limits<std::uint64_t>::max()
        && properties_->current().same_owner(token.data_->current)
        && properties_->next_readonly().same_owner(token.data_->next)
        && gpu_edit_current(token.data_->gpu, factory_);
}
bool LayerGroupOwner::commit_bindings(LayerGroupBindingsEdit&& token) noexcept {
    if (!can_commit_bindings(token)) return false;
    child_banks_[0].swap(token.data_->current_members);
    child_banks_[1].swap(token.data_->next_members);
    current_children_=0;next_children_=token.data_->shared?0:1;
    publish_gpu_edit(token.data_->gpu, factory_, intermediate_layers_);
    std::swap(metadata_,token.data_->metadata);
    ++revision_;token.data_->committed=true;return true;
}
LayerGroupBindingsEdit LayerGroupOwner::stage_rollback() const {
    auto data = std::make_unique<LayerGroupBindingsEdit::Data>();
    data->owner = shared_from_this();
    data->revision = revision_;
    data->prior_properties = *properties_;
    data->current_members = child_banks_[0];
    data->next_members = child_banks_[1];
    data->prior_current = current_children_;
    data->prior_next = next_children_;
    data->metadata = metadata_;
    data->gpu.candidate = intermediate_layers_;
    LayerGroupBindingsEdit result;
    result.data_ = std::move(data);
    return result;
}
void LayerGroupOwner::rollback(LayerGroupBindingsEdit&& state) noexcept {
    auto& token = state.data_;
    if (!token || token->owner.get() != this || !token->prior_properties || token->committed) std::terminate();
    std::swap(*properties_, *token->prior_properties);
    child_banks_[0].swap(token->current_members);
    child_banks_[1].swap(token->next_members);
    current_children_ = token->prior_current;
    next_children_ = token->prior_next;
    std::swap(metadata_, token->metadata);
    intermediate_layers_.swap(token->gpu.candidate);
    revision_ = token->revision;
    token->committed = true;
}
bool LayerGroupOwner::has_external_property_leases() const noexcept {
    return properties_->has_external_leases();
}
const LayerGroupOwner::Children& LayerGroupOwner::named_children(bool pending) const noexcept {
    return child_banks_[pending ? next_children_ : current_children_];
}
std::size_t LayerGroupOwner::declared_membership_bytes(const Children& first,const Children& second) {
    std::size_t total=0;
    for (const auto* selected:{&first,&second}) for (const auto& entry:*selected) {
        const auto fixed=sizeof(Children::value_type);
        if (entry.first.capacity()>std::numeric_limits<std::size_t>::max()-fixed
            || fixed+entry.first.capacity()>std::numeric_limits<std::size_t>::max()-total)
            throw std::length_error("Group membership metadata overflow");
        total+=fixed+entry.first.capacity();
    }
    return total;
}
std::size_t LayerGroupOwner::declared_owned_metadata_bytes() const {
    const auto members=declared_membership_bytes(child_banks_[0],child_banks_[1]);
    const auto gpu_count = std::size_t(bool(intermediate_layers_[0]))
        + std::size_t(intermediate_layers_[1] && intermediate_layers_[1] != intermediate_layers_[0]);
    const auto base=sizeof(LayerGroupOwner)+sizeof(LayerPropertyBanks)+gpu_count*sizeof(LayerGpuOwner);
    if (factory_.default_charset_metadata_bytes>std::numeric_limits<std::size_t>::max()-base)
        throw std::length_error("Group charset callback metadata overflow");
    const auto fixed=base+factory_.default_charset_metadata_bytes;
    if (members>std::numeric_limits<std::size_t>::max()-fixed)
        throw std::length_error("Group owned metadata overflow");
    // Property/Event payload and R Source pixels are owned/accounted elsewhere.
    // Allocator/control-block overhead is outside this declared-capacity metric.
    return fixed+members;
}
std::size_t LayerGroupOwner::binding_validation_metadata_bytes() noexcept {
    return sizeof(BindingValidationScratch);
}
LayerGroupMetadata LayerGroupOwner::metadata() const {
    auto metadata=metadata_;
    if(!metadata.wrapped && metadata.intermediate_enabled) {
        // True clones/assignment share these actual GPU receivers. Their
        // mutable Surface cells are the authority; per-wrapper configuration
        // stays independent and a query never renders or rewrites another Group.
        if(intermediate_layers_[0])metadata.current_intermediate=intermediate_layers_[0]->property(false).surface();
        if(intermediate_layers_[1])metadata.next_intermediate=intermediate_layers_[1]->property(false).surface();
    }
    return metadata;
}
std::shared_ptr<LayerGpuOwner> LayerGroupOwner::intermediate_layer(bool pending) const noexcept {
    return intermediate_layers_[pending ? 1 : 0];
}
void LayerGroupOwner::set_metadata(LayerGroupMetadata metadata) {
    if (metadata.intermediate_format != 1 && metadata.intermediate_format != 2)
        throw std::invalid_argument("group intermediate format is outside the proved domain");
    validate_alias(metadata.current_intermediate); validate_alias(metadata.next_intermediate);
    auto gpu = prepare_gpu_bindings(factory_, intermediate_layers_, metadata_, metadata);
    if (!gpu_edit_current(gpu, factory_)) throw std::logic_error("Group GPU metadata changed during preparation");
    touch();
    publish_gpu_edit(gpu, factory_, intermediate_layers_);
    metadata_ = std::move(metadata);
}
LayerGroupSurfaceEdit LayerGroupOwner::prepare_surface(std::shared_ptr<SurfaceSourceOwner> source) const {
    if (source && source->format() == SurfaceSourceFormat::gray8)
        throw std::logic_error("gray Group SetSurface is outside the supported property domain");
    auto data = std::make_unique<LayerGroupSurfaceEdit::Data>();
    data->owner = shared_from_this();
    data->current = properties_->current(); data->next = properties_->next_readonly();
    std::vector<LayerPropertyWrite> writes;
    for (const auto& view : {data->current,data->next}) {
        if (!view.valid()) throw std::logic_error("Group SetSurface has an unavailable selected property");
        if (!writes.empty() && view.same_owner(data->current)) continue;
        auto value = view.snapshot();
        if (value.node.kind != SceneNodeKind::group || !value.group_backlink.lock() || value.animation_state)
            throw std::logic_error("Group SetSurface requires its actual PropertyHolder receiver");
        value.surface = source ? LayerSurfaceAlias{LayerSurfaceAvailability::available,{},source}
            : LayerSurfaceAlias{LayerSurfaceAvailability::absent,{},{}};
        value.node.ordinary_mask.reset();
        value.cache = {LayerSurfaceAvailability::absent,{},{}};
        writes.push_back({view,std::move(value)});
    }
    data->properties = factory_.properties->prepare(std::move(writes));
    LayerGroupSurfaceEdit edit; edit.data_ = std::move(data); return edit;
}
bool LayerGroupOwner::can_commit_surface(const LayerGroupSurfaceEdit& edit) const noexcept {
    return edit.data_ && edit.data_->owner.get() == this && !edit.data_->committed
        && properties_->current().same_owner(edit.data_->current)
        && properties_->next_readonly().same_owner(edit.data_->next)
        && factory_.properties->can_commit(edit.data_->properties);
}
bool LayerGroupOwner::commit_surface(LayerGroupSurfaceEdit&& edit) noexcept {
    if (!can_commit_surface(edit)) return false;
    if (!factory_.properties->commit(std::move(edit.data_->properties))) std::terminate();
    edit.data_->committed = true; return true;
}
LayerGroupPublication LayerGroupOwner::prepare_next_publication() const {
    if (revision_ == std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("group publication revision exhausted");
    auto data = std::make_unique<LayerGroupPublication::Data>();
    data->owner = shared_from_this(); data->revision = revision_;
    data->current = properties_->current(); data->next = properties_->next_readonly();
    if (!data->next.valid()) throw std::logic_error("Group publication has an unavailable NEXT property");
    const auto warm=metadata();
    data->retired_intermediate=warm.current_intermediate;
    data->selected_intermediate=warm.next_intermediate;
    data->gpu_sources=capture_gpu_sources(intermediate_layers_);
    if (current_children_ != next_children_) for (const auto& entry : child_banks_[current_children_]) {
        const auto fixed = sizeof(Children::value_type);
        if (entry.first.capacity() > std::numeric_limits<std::size_t>::max() - fixed
            || fixed + entry.first.capacity() > std::numeric_limits<std::size_t>::max() - sizeof(LayerGroupPublication::Data)
                - data->retired_children_bytes)
            throw std::length_error("retired Group membership metadata overflow");
        data->retired_children_bytes += fixed + entry.first.capacity();
    }
    LayerGroupPublication edit; edit.data_ = std::move(data); return edit;
}
bool LayerGroupOwner::can_commit_next(const LayerGroupPublication& edit) const noexcept {
    return edit.data_ && edit.data_->owner.get() == this && !edit.data_->committed
        && edit.data_->revision == revision_ && revision_ != std::numeric_limits<std::uint64_t>::max()
        && properties_->current().same_owner(edit.data_->current)
        && properties_->next_readonly().same_owner(edit.data_->next)
        && gpu_sources_current(edit.data_->gpu_sources,intermediate_layers_);
}
bool LayerGroupOwner::commit_next(LayerGroupPublication&& edit) noexcept {
    if (!can_commit_next(edit)) return false;
    auto& data = *edit.data_;
    data.retired_property = properties_->publish_next();
    if (current_children_ != next_children_)
        data.retired_children.swap(child_banks_[current_children_]);
    current_children_ = next_children_;
    // Preparation retained the actual shared receiver aliases. Keep the old
    // private mirror too, and publish only that validated NEXT snapshot here.
    data.retired_metadata_intermediate = std::move(metadata_.current_intermediate);
    metadata_.current_intermediate = data.selected_intermediate;
    data.retired_gpu = std::move(intermediate_layers_[0]);
    intermediate_layers_[0] = intermediate_layers_[1];
    ++revision_; data.committed = true; return true;
}
LayerGroupWarmEdit LayerGroupOwner::prepare_warm(std::optional<LayerSurfaceAlias> current,
        std::optional<LayerSurfaceAlias> next, bool next_redrawn) const {
    if (!current && !next) throw std::invalid_argument("warm publication requires an explicit phase update");
    if (revision_==std::numeric_limits<std::uint64_t>::max())
        throw std::length_error("Group warm publication revision exhausted");
    for (const auto* selected:{&current,&next}) if (*selected) {
        validate_alias(**selected);
        if ((**selected).availability==LayerSurfaceAvailability::unsupported)
            throw std::invalid_argument("Group warm update must be a source or explicit clear");
    }
    auto data=std::make_unique<LayerGroupWarmEdit::Data>();
    data->owner=shared_from_this();data->revision=revision_;
    const auto before=metadata();
    data->previous={before.current_intermediate,before.next_intermediate};
    data->gpu_sources=capture_gpu_sources(intermediate_layers_);
    data->candidate={current ? *current : data->previous[0],
                     next ? *next : data->previous[1]};
    data->gpu.candidate = intermediate_layers_;
    if (factory_.gpu_renderer && metadata_.intermediate_enabled) {
        if (!data->gpu.candidate[0] || !data->gpu.candidate[1])
            throw std::logic_error("warm GPU publication has no actual enabled receiver");
        if (next_redrawn && next && data->gpu.candidate[0] == data->gpu.candidate[1])
            data->gpu.candidate[1] = LayerGpuOwner::create(factory_.properties, factory_.gpu_renderer);
        if (data->gpu.candidate[0] == data->gpu.candidate[1]) {
            if (current && next && current->source_owner != next->source_owner)
                throw std::logic_error("shared GPU receiver cannot publish two distinct phase Sources");
            data->candidate[0] = data->candidate[1] = current ? *current : *next;
        }
        prepare_gpu_writes(data->gpu, factory_, {current ? std::optional<LayerSurfaceAlias>(data->candidate[0]) : std::nullopt,
            next ? std::optional<LayerSurfaceAlias>(data->candidate[1]) : std::nullopt});
    }
    LayerGroupWarmEdit edit;edit.data_=std::move(data);return edit;
}
bool LayerGroupOwner::can_commit_warm(const LayerGroupWarmEdit& edit) const noexcept {
    return edit.data_ && edit.data_->owner.get()==this && !edit.data_->committed
        && edit.data_->revision==revision_ && revision_!=std::numeric_limits<std::uint64_t>::max()
        && gpu_sources_current(edit.data_->gpu_sources,intermediate_layers_)
        && gpu_edit_current(edit.data_->gpu, factory_);
}
bool LayerGroupOwner::commit_warm(LayerGroupWarmEdit&& edit) noexcept {
    if (!can_commit_warm(edit)) return false;
    // previous owns both replaced aliases before any assignment can release a
    // last Source lease. No child/property/service/default-charset mutation.
    publish_gpu_edit(edit.data_->gpu, factory_, intermediate_layers_);
    metadata_.current_intermediate=edit.data_->candidate[0];
    metadata_.next_intermediate=edit.data_->candidate[1];
    ++revision_;edit.data_->committed=true;return true;
}
LayerSurfaceAlias LayerGroupOwner::surface() const {
    if (!metadata_.wrapped && metadata_.intermediate_enabled && intermediate_layers_[0])
        return intermediate_layers_[0]->property(false).surface();
    if (!metadata_.wrapped && metadata_.current_intermediate.availability != LayerSurfaceAvailability::absent)
        return metadata_.current_intermediate;
    return properties_->current().surface();
}
std::vector<std::shared_ptr<LayerOwnedChild>> LayerGroupOwner::children(bool pending) const {
    const auto& selected = child_banks_[pending ? next_children_ : current_children_];
    std::vector<std::shared_ptr<LayerOwnedChild>> result;
    result.reserve(selected.size());
    for (const auto& entry : selected) result.push_back(entry.second);
    return result;
}
void LayerGroupOwner::bind_child(std::string name, std::shared_ptr<LayerOwnedChild> child, bool pending) {
    if (!child || name.size() > 1024 || name.find('\0') != name.npos)
        throw std::invalid_argument("group child requires a bounded key and actual owner");
    auto& selected = child_banks_[pending ? next_children_ : current_children_];
    if (!selected.count(name) && selected.size() == Scene::maximum_checkpoint_nodes)
        throw std::length_error("group child membership budget exceeded");
    Children candidate;
    candidate.emplace(name, child);
    validate_children(identity(), candidate);
    touch();
    selected.insert_or_assign(std::move(name), std::move(child));
}
void LayerGroupOwner::erase_child(std::string_view name, bool pending) {
    auto& selected = child_banks_[pending ? next_children_ : current_children_];
    const auto found = selected.find(name);
    if (found != selected.end()) { touch(); selected.erase(found); }
}
void LayerGroupOwner::project(Scene& destination, SceneNodeId parent,
                              SceneNodeId& next_id, bool pending) const {
    project_selected(destination,parent,next_id,pending,nullptr);
}
void LayerGroupOwner::display_project(Scene& destination, SceneNodeId parent,
        SceneNodeId& next_id, bool pending, LayerDisplayContext context) const {
    project_selected(destination,parent,next_id,pending,&context);
}
void LayerGroupOwner::project_selected(Scene& destination, SceneNodeId parent,
        SceneNodeId& next_id, bool pending, const LayerDisplayContext* display) const {
    auto selected = property(pending);
    if (!selected.valid()) throw std::logic_error("group property is empty after a failed fork");
    LayerDisplayContext children_context;
    bool draw=true;
    if (display) {
        const auto alpha=layer_display_alpha(*selected.value_readonly(),*display);
        draw=bool(alpha);
        children_context.alpha=alpha.value_or(0);
    }
    const auto backlink = selected.group_backlink();
    if (!backlink) throw std::logic_error("retired PropertyHolder Group backlink is unsupported");
    auto node = selected.snapshot().node;
    node.intermediate.enabled = backlink->metadata_.intermediate_enabled;
    node.intermediate.raw_format = backlink->metadata_.intermediate_format;
    if (!draw) {
        // Logical envelope collection includes hidden descendants. Retain the
        // selected geometry/resources, but disable this frame's draw traversal
        // and target admission. Envelope collection still uses the original
        // affine geometry. This is only the frame projection, not a live edit.
        node.properties.visible=false;
        node.properties.transform_active=false;
    }
    // Existing ordinary offscreen contract: children receive alpha one;
    // this Group and its ancestors apply alpha once at final composition.
    if (draw && node.intermediate.enabled) children_context.alpha=1;
    const auto id = take_id(next_id);
    destination.create(id, std::move(node), parent);
    // The actual PropertyHolder DisplayInner delegates to its original Group,
    // not necessarily the new receiver that shares this property on assignment.
    for (const auto& child : backlink->children(pending)) {
        if (display) child->display_project(destination,id,next_id,pending,children_context);
        else child->project(destination,id,next_id,pending);
    }
}
const std::shared_ptr<LayerRendererOwner>& LayerGroupOwner::renderer() const noexcept {
    return factory_.renderer;
}
void LayerGroupOwner::set_next_children(Children children) {
    validate_children(identity(), children);
    touch();
    const auto slot = current_children_ == 0 ? 1U : 0U;
    child_banks_[slot] = std::move(children);
    next_children_ = slot;
}
} // namespace selenis
