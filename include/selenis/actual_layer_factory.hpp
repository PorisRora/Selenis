// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/actual_layer_binding.hpp"
#include "selenis/actual_cpu_layer_renderer.hpp"
#include "selenis/encoding.hpp"
#include "selenis/layer_event_registry.hpp"
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace selenis {
enum class ActualLayerPhase { current, next };
// A prepared new registry node, not a published wrapper. Only the caller's
// isolated candidate map/event registry may receive it before joint commit.
class ActualLayerRegistration final {
public:
    ActualLayerRegistration() = default;
    ActualLayerRegistration(ActualLayerRegistration&&) noexcept = default;
    ActualLayerRegistration& operator=(ActualLayerRegistration&&) noexcept = default;
    ActualLayerRegistration(const ActualLayerRegistration&) = delete;
    ActualLayerRegistration& operator=(const ActualLayerRegistration&) = delete;
    SceneNodeId id() const noexcept { return node_.empty() ? scene_root : node_.key(); }
    const ActualLayerBinding& binding() const {
        if (node_.empty()) throw std::logic_error("actual registry registration has already transferred");
        return node_.mapped();
    }
    void set_deep_domain(bool value) noexcept { if (!node_.empty()) node_.mapped().set_deep_domain(value); }
    void set_producer(OrdinaryLayerProducer producer,std::string key) {
        if (node_.empty()) throw std::logic_error("actual registration was already transferred");
        node_.mapped().set_producer(producer,std::move(key));
    }
private:
    friend class ActualLayerFactory;
    ActualLayerEntries::node_type node_;
};
class ActualLayerFactory final {
public:
    using Admit = std::function<void(std::size_t)>;
    ActualLayerFactory(std::shared_ptr<LayerPropertyOwners> properties,
            std::shared_ptr<ActualCpuLayerRenderer> renderer,
            std::shared_ptr<const EngineCharset> encoding_default,Admit admit,
            std::shared_ptr<LayerGpuResetServices> gpu_renderer = {})
        : properties_(std::move(properties)),renderer_(std::move(renderer)),
          encoding_default_(std::move(encoding_default)),admit_(std::move(admit)),gpu_renderer_(std::move(gpu_renderer)) {
        if (!properties_ || !renderer_ || !encoding_default_ || !admit_)
            throw std::invalid_argument("actual layer factory requires real property/render/encoding and budget owners");
        (void)engine_charset(static_cast<std::int32_t>(*encoding_default_));
    }
    const std::shared_ptr<LayerPropertyOwners>& properties() const noexcept { return properties_; }
    const std::shared_ptr<ActualCpuLayerRenderer>& renderer() const noexcept { return renderer_; }
    bool owns(const ActualLayerBinding& binding) const noexcept {
        if (!binding.has_actual_owner()) return false;
        const auto group=binding.actual_group();
        if (group && group->renderer()!=renderer_) return false;
        if (const auto gpu=binding.actual_gpu()) if (gpu->renderer()!=gpu_renderer_) return false;
        for (const auto& selected:{binding.current(),binding.next_readonly()}) {
            if (!properties_->owns(selected)) return false;
            const auto* value=selected.value_readonly();
            if (!value || !value->event_state || value->animation_state) return false;
            if (bool(binding.actual_emote()) != bool(value->emote_surface)) return false;
            if (value->emote_surface && value->emote_surface->cache()!=renderer_->sources()) return false;
            if (group) {
                if (value->node.kind!=SceneNodeKind::group || !value->group_backlink.lock()) return false;
            } else if (value->node.kind==SceneNodeKind::group || !value->group_backlink.expired()) return false;
        }
        return true; // Same authority/services/subtype; registry identity is checked separately.
    }
    ActualLayerRegistration allocate_group(SceneNodeId id,bool current_only) const {
        // First isolated import phase: main/S keeps all returned registrations
        // and actual Group leases before constructing ANY imported backlinks.
        LayerPropertyValue initial;initial.node.kind=SceneNodeKind::group;
        initial.surface.availability=initial.cache.availability=LayerSurfaceAvailability::absent;
        return fresh_group(id,std::move(initial),current_only);
    }
    ActualLayerRegistration fresh_group(SceneNodeId id,LayerPropertyValue initial,bool current_only) const {
        // Only the actual creation record's explicit plain-Group branch calls
        // this. A restored Scene node does not imply Group identity/membership.
        if (initial.node.kind!=SceneNodeKind::group || initial.animation_state || initial.event_state
            || !initial.group_backlink.expired())
            throw std::invalid_argument("fresh Group requires an unbound ordinary creation value");
        admit_new(sizeof(LayerGroupOwner)+sizeof(LayerPropertyBanks)+sizeof(std::shared_ptr<const EngineCharset>));
        auto group=LayerGroupOwner::create(group_factory());
        const auto selected=group->property(false);
        initial.event_state=selected.event_state(); initial.group_backlink=group;
        auto edit=properties_->prepare({{selected,std::move(initial)}});
        admit_new(group->declared_owned_metadata_bytes());
        if (!properties_->can_commit(edit)) throw std::logic_error("fresh Group initialization became stale");
        if (!properties_->commit(std::move(edit))) std::terminate();
        edit.retire(); // Unpublished constructor default contains no captures.
        return registration(id,ActualLayerBinding(std::move(group),current_only));
    }
    ActualLayerRegistration fresh_leaf(SceneNodeId id,LayerPropertyValue initial,
            LayerLeafInteraction input,bool current_only) const {
        if (initial.node.kind==SceneNodeKind::group || initial.animation_state || initial.event_state
            || !initial.group_backlink.expired())
            throw std::invalid_argument("fresh ordinary leaf requires its actual image/solid creation value");
        admit_new(sizeof(LayerPropertyChild));
        auto property=properties_->create(std::move(initial));
        if (gpu_renderer_ && current_only) {
            admit_new(sizeof(LayerGpuOwner));
            auto gpu=LayerGpuOwner::create(properties_,gpu_renderer_);
            gpu->initialize_isolated_alias(property,input);
            return registration(id,ActualLayerBinding(std::move(gpu)));
        }
        auto child=std::make_shared<LayerPropertyChild>(LayerPropertyBanks(std::move(property),current_only),input);
        return registration(id,ActualLayerBinding(std::move(child)));
    }
    ActualLayerRegistration fresh_emote(SceneNodeId id,std::shared_ptr<EmoteSurface> surface,
            LayerPropertyValue initial,bool current_only) const {
        if (!surface || surface->cache()!=renderer_->sources() || !surface->player()
            || initial.event_state || initial.animation_state || initial.emote_surface
            || !initial.group_backlink.expired())
            throw std::invalid_argument("fresh E-mote requires its loaded same-authority Surface");
        admit_new(sizeof(LayerEmoteOwner)+surface->declared_metadata_bytes());
        auto owner=LayerEmoteOwner::create(properties_,std::move(surface),std::move(initial),current_only);
        return registration(id,ActualLayerBinding(std::move(owner)));
    }
    ActualLayerRegistration clone_emote(SceneNodeId id,const ActualLayerBinding& source) const {
        qualify(source);
        if (!source.actual_emote()) throw std::invalid_argument("E-mote clone requires its actual owner");
        admit_new(sizeof(LayerEmoteOwner)+source.actual_emote()->surface(false)->declared_metadata_bytes());
        auto clone=std::dynamic_pointer_cast<LayerEmoteOwner>(source.actual_emote()->clone_owner(true));
        if (!clone) throw std::logic_error("E-mote Clone returned another actual subtype");
        return registration(id,ActualLayerBinding(std::move(clone)));
    }
    ActualLayerRegistration clone_group(SceneNodeId id,const ActualLayerBinding& source,bool copy_state) const {
        const auto group=source.actual_group();
        if (!group) throw std::invalid_argument("Group clone requires an actual registered Group receiver");
        qualify(source);
        admit_new(group->declared_owned_metadata_bytes(),LayerGroupOwner::binding_validation_metadata_bytes());
        auto copied=group->clone(copy_state);
        // The source factory's real services are retained. True assignment
        // preserves ORIGINAL backlinks, properties and child objects; it never
        // retargets the shared property backlink to this newly created receiver.
        return registration(id,ActualLayerBinding(std::move(copied),copy_state && source.current_only()));
    }
    ActualLayerRegistration isolated_group(SceneNodeId id,LayerPropertyView current,LayerPropertyView next,
            LayerGroupOwner::Children current_members,LayerGroupOwner::Children next_members,
            LayerGroupMetadata metadata,bool shared_membership,bool current_only) const {
        // Convenience for an ALREADY reconstructed exact backlink graph only.
        // Self/mutual backlinks require allocate_group for ALL actual owners,
        // then real alias/backlink/membership reconstruction on those retained
        // fresh owners, all qualification, and only then candidate binding.
        qualify_aliases(current,next);
        // Incoming maps already belong to the isolated importer. It credits
        // their construction before calling this API; no live map is copied.
        const auto member_bytes=LayerGroupOwner::declared_membership_bytes(current_members,next_members);
        const auto fixed=sizeof(LayerGroupOwner)+sizeof(LayerPropertyBanks)+sizeof(std::shared_ptr<const EngineCharset>);
        if (member_bytes>std::numeric_limits<std::size_t>::max()-fixed)
            throw std::length_error("isolated Group membership metadata overflow");
        admit_new(fixed+member_bytes,LayerGroupOwner::binding_validation_metadata_bytes());
        auto group=LayerGroupOwner::create(group_factory());
        group->initialize_isolated_aliases(std::move(current),std::move(next),
            std::move(current_members),std::move(next_members),std::move(metadata),shared_membership);
        return registration(id,ActualLayerBinding(std::move(group),current_only));
    }
    ActualLayerRegistration isolated_leaf(SceneNodeId id,LayerPropertyView current,LayerPropertyView next,
            LayerLeafInteraction input,bool current_only,bool force_cpu_leaf = false) const {
        qualify_aliases(current,next);
        for (const auto& selected:{current,next}) {
            const auto* value=selected.value_readonly();
            if (!value || value->node.kind==SceneNodeKind::group || value->animation_state || !value->group_backlink.expired())
                throw std::invalid_argument("isolated ordinary leaf aliases cannot fabricate Group/Animation subtypes");
        }
        if (gpu_renderer_ && current_only && !force_cpu_leaf) {
            if (!current.same_owner(next))
                throw std::invalid_argument("current-only GPU leaf has distinct property aliases");
            admit_new(sizeof(LayerGpuOwner));
            auto gpu=LayerGpuOwner::create(properties_,gpu_renderer_);
            gpu->initialize_isolated_alias(current,input);
            return registration(id,ActualLayerBinding(std::move(gpu)));
        }
        admit_new(sizeof(LayerPropertyChild));
        auto child=std::make_shared<LayerPropertyChild>(
            LayerPropertyBanks::from_aliases(std::move(current),std::move(next),current_only),input);
        return registration(id,ActualLayerBinding(std::move(child)));
    }
    std::shared_ptr<LayerGpuOwner> isolated_intermediate(LayerPropertyView property) const {
        if(!gpu_renderer_ || !properties_->owns(property))
            throw std::logic_error("isolated intermediate requires the actual destination GPU/property services");
        admit_new(sizeof(LayerGpuOwner));
        auto receiver=LayerGpuOwner::create(properties_,gpu_renderer_);
        receiver->initialize_isolated_intermediate(std::move(property));return receiver;
    }
    void qualify(const ActualLayerBinding& binding) const {
        (void)binding.actual_object(); // The ordinary factory never blesses legacy bank-only identity.
        const auto current=binding.current(),next=binding.next_readonly();
        qualify_aliases(current,next);
        for (const auto& selected:{current,next}) {
            const auto* value=selected.value_readonly();
            if (bool(binding.actual_emote()) != bool(value->emote_surface)
                || (value->emote_surface && value->emote_surface->cache()!=renderer_->sources()))
                throw std::logic_error("actual E-mote payload belongs to another subtype or Source authority");
        }
        if (const auto gpu=binding.actual_gpu()) if (gpu->renderer()!=gpu_renderer_)
            throw std::logic_error("actual GPU layer uses another renderer generation");
        if (const auto group=binding.actual_group()) {
            if (group->renderer()!=renderer_)
                throw std::logic_error("actual Group uses another renderer generation");
            for (const auto& property:{current,next}) {
                const auto* value=property.value_readonly();
                if (!value || value->node.kind!=SceneNodeKind::group || !value->group_backlink.lock() || value->animation_state)
                    throw std::logic_error("actual Group property is not its supported PropertyHolder domain");
            }
        } else {
            for (const auto& property:{current,next}) {
                const auto* value=property.value_readonly();
                if (!value || value->node.kind==SceneNodeKind::group || value->animation_state || !value->group_backlink.expired())
                    throw std::logic_error("ordinary factory binding is not its supported leaf subtype");
            }
        }
    }
    void qualify_event(SceneNodeId id,const ActualLayerBinding& binding,
            const LayerEventRegistry& events,ActualLayerPhase phase) const {
        qualify(binding);
        const auto selected=phase==ActualLayerPhase::next ? binding.next_readonly() : binding.current();
        if (events.holder(id)!=selected.event_state())
            throw std::logic_error("actual registry event binding does not select the same property holder");
    }
    void bind_candidate(ActualLayerRegistration&& prepared,ActualLayerEntries& candidate,
            LayerEventRegistry& events,ActualLayerPhase phase) const {
        const auto id=prepared.id();
        if (id==scene_root || candidate.count(id) || candidate.size()>=LayerPropertyOwners::maximum_owners)
            throw std::logic_error("actual registry candidate identity is root, duplicate or full");
        qualify(prepared.binding());
        admit_new(prepared.binding().actual_group()
            ? prepared.binding().actual_group()->declared_owned_metadata_bytes()
            : prepared.binding().actual_gpu() ? sizeof(LayerGpuOwner)
            : prepared.binding().actual_emote() ? sizeof(LayerEmoteOwner) : sizeof(LayerPropertyChild));
        const auto selected=phase==ActualLayerPhase::next
            ? prepared.binding().next_readonly() : prepared.binding().current();
        if (!events.bind(id,selected.event_state()))
            throw std::length_error("actual registry candidate event binding was refused");
        // Default std::allocator and scalar std::less: transfer is nonallocating.
        // No callback/provider/reentry is permitted between these two steps.
        auto inserted=candidate.insert(std::move(prepared.node_));
        if (!inserted.inserted) std::terminate();
        // All fallible property-domain/authority checks preceded insertion.
        // This exact holder check has no DTO allocation and no external calls.
        if (events.holder(id)!=selected.event_state()) std::terminate();
    }
    void bind_prepared_candidate(ActualLayerRegistration&& prepared,ActualLayerEntries& candidate,
            LayerEventRegistry& events,ActualLayerPhase phase,const LayerPropertyEdit& values) const {
        const auto id=prepared.id();
        if (id==scene_root || candidate.count(id) || candidate.size()>=LayerPropertyOwners::maximum_owners)
            throw std::logic_error("prepared actual registry identity is root, duplicate or full");
        const auto& binding=prepared.binding();
        const auto group=binding.actual_group();
        if (!group || group->renderer()!=renderer_)
            throw std::logic_error("prepared ordinary registration has no genuine Group/render authority");
        for (const auto& selected:{binding.current(),binding.next_readonly()}) {
            const auto* value=values.candidate(selected);
            if (!properties_->owns(selected) || !value || value->node.kind!=SceneNodeKind::group
                || value->animation_state || value->group_backlink.lock()!=group
                || !value->event_state || value->event_state!=selected.event_state())
                throw std::logic_error("prepared actual Group lacks its same-token primary ownership recipe");
        }
        admit_new(group->declared_owned_metadata_bytes());
        const auto selected=phase==ActualLayerPhase::next?binding.next_readonly():binding.current();
        if (!events.bind(id,selected.event_state()))
            throw std::length_error("prepared actual Group event binding was refused");
        auto inserted=candidate.insert(std::move(prepared.node_));
        if (!inserted.inserted || events.holder(id)!=selected.event_state()) std::terminate();
    }
private:
    void qualify_aliases(const LayerPropertyView& current,const LayerPropertyView& next) const {
        if (!current.valid() || !next.valid() || !properties_->owns(current) || !properties_->owns(next)
            || !current.event_state() || !next.event_state())
            throw std::logic_error("actual factory aliases belong to an unavailable or foreign property authority");
    }
    LayerGroupFactory group_factory() const {
        const auto charset=encoding_default_;
        auto default_charset=[charset]{return static_cast<std::uint32_t>(*charset);};
        return {properties_,renderer_,std::move(default_charset),sizeof(default_charset),gpu_renderer_};
    }
    void admit_new(std::size_t object_bytes,std::size_t helper_bytes=0) const {
        constexpr auto fixed=sizeof(ActualLayerRegistration)+sizeof(ActualLayerEntries::value_type);
        if (object_bytes>std::numeric_limits<std::size_t>::max()-fixed
            || helper_bytes>std::numeric_limits<std::size_t>::max()-fixed-object_bytes)
            throw std::length_error("actual registry construction metadata overflow");
        admit_(fixed+object_bytes+helper_bytes); // Trusted combined owner/registry/retirement budget.
    }
    ActualLayerRegistration registration(SceneNodeId id,ActualLayerBinding binding) const {
        if (id==scene_root) throw std::invalid_argument("actual registry registration cannot use root identity");
        qualify(binding);
        admit_new(binding.actual_group() ? binding.actual_group()->declared_owned_metadata_bytes()
            : binding.actual_gpu() ? sizeof(LayerGpuOwner)
            : binding.actual_emote() ? sizeof(LayerEmoteOwner) : sizeof(LayerPropertyChild));
        ActualLayerEntries isolated;
        isolated.emplace(id,std::move(binding));
        ActualLayerRegistration prepared;prepared.node_=isolated.extract(id);return prepared;
    }
    std::shared_ptr<LayerPropertyOwners> properties_;
    std::shared_ptr<ActualCpuLayerRenderer> renderer_;
    std::shared_ptr<const EngineCharset> encoding_default_;
    Admit admit_;
    std::shared_ptr<LayerGpuResetServices> gpu_renderer_;
};
} // namespace selenis
