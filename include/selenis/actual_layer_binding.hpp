// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/layer_group_owner.hpp"
#include "selenis/layer_gpu_owner.hpp"
#include "selenis/layer_emote_owner.hpp"
#include <map>
#include <optional>
#include <string>
#include <stdexcept>
#include <utility>

namespace selenis {
// Copying this registry value shares the actual object; selector authority is
// always that object. Legacy standalone banks remain an explicit separate path.
enum class OrdinaryLayerProducer { coordinator, plain_group, image_solid, emote };
class ActualLayerBinding final {
public:
    ActualLayerBinding(LayerPropertyBanks banks,OrdinaryLayerProducer producer=OrdinaryLayerProducer::coordinator,
            std::string key={}) : legacy_(std::move(banks)),producer_(producer),key_(std::move(key)) {}
    OrdinaryLayerProducer producer() const noexcept { return producer_; }
    const std::string& member_key() const noexcept { return key_; }
    void set_producer(OrdinaryLayerProducer producer,std::string key) {
        if (key.size()>1024 || key.find('\0')!=key.npos)
            throw std::invalid_argument("actual installation requires its bounded original member key");
        producer_=producer;key_=std::move(key);
    }
    LayerPropertyBanks bank_aliases() const {
        return LayerPropertyBanks::from_aliases(current(),next_readonly(),current_only());
    }
    const void* actual_identity() const noexcept {
        return group_?group_->identity():gpu_?gpu_->identity():emote_?emote_->identity():child_?child_->identity():nullptr;
    }
    ActualLayerBinding(std::shared_ptr<LayerPropertyChild> child) : child_(std::move(child)) {
        if (!child_) throw std::invalid_argument("actual leaf binding is null");
    }
    explicit ActualLayerBinding(std::shared_ptr<LayerGpuOwner> gpu) : gpu_(std::move(gpu)) {
        if (!gpu_) throw std::invalid_argument("actual GPU binding is null");
    }
    explicit ActualLayerBinding(std::shared_ptr<LayerEmoteOwner> emote) : emote_(std::move(emote)) {
        if (!emote_) throw std::invalid_argument("actual E-mote binding is null");
    }
    ActualLayerBinding(std::shared_ptr<LayerGroupOwner> group, bool current_only = false)
        : group_(std::move(group)), group_current_only_(current_only) {
        if (!group_) throw std::invalid_argument("actual Group binding is null");
    }
    LayerPropertyView current() const noexcept {
        return group_ ? group_->property(false) : gpu_ ? gpu_->property(false) : emote_ ? emote_->property(false) : child_ ? child_->property(false) : legacy_->current();
    }
    LayerPropertyView next_readonly() const noexcept {
        // The wrapper flag selects CURRENT only for GetNextWritable. Readonly
        // still reports the existing NEXT alias; it never repairs an empty fork.
        return group_ ? group_->property(true) : gpu_ ? gpu_->property(true) : emote_ ? emote_->property(true) : child_ ? child_->property(true) : legacy_->next_readonly();
    }
    LayerPropertyView next_writable(LayerPropertyOwners& factory) {
        const auto existing=current();
        if (!factory.owns(existing)) throw std::logic_error("actual binding belongs to another property authority");
        if (group_) return group_current_only_ ? existing : group_->writable_property();
        if (gpu_) return existing;
        if (emote_) return emote_->writable_property();
        return child_ ? child_->banks().next_writable(factory) : legacy_->next_writable(factory);
    }
    bool current_only() const noexcept {
        return group_ ? group_current_only_ : gpu_ ? true : emote_ ? emote_->current_only() : child_ ? child_->banks().current_only() : legacy_->current_only();
    }
    LayerPropertyView publish_next() {
        if (group_) throw std::logic_error("Group NEXT requires its real recursive publication consumer");
        if (gpu_) return {}; // This actual receiver is explicitly current-only.
        if (emote_) return emote_->publish_next();
        return child_ ? child_->banks().publish_next() : legacy_->publish_next();
    }
    void set_group_current_only(bool value) noexcept {
        if (!group_) std::terminate();
        group_current_only_=value;
    }
    // Pure call-only inspection. The operation must not edit a bank/property,
    // invoke foreign callbacks, or retain the borrowed view after returning.
    // Actual Group/GPU views retain their existing owning-query path.
    template<class Operation>
    void inspect_selected_property(bool pending,Operation&& operation) const {
        if (legacy_) {
            operation(legacy_->properties_[pending ? legacy_->next_ : legacy_->current_]);
        } else if (child_) {
            const auto& banks=child_->banks();
            operation(banks.properties_[pending ? banks.next_ : banks.current_]);
        } else {
            const auto selected=pending ? next_readonly() : current();
            operation(selected);
        }
    }
    bool distinct() const noexcept {
        if (legacy_) return legacy_->distinct();
        if (child_) return child_->banks().distinct();
        return !current().same_owner(next_readonly());
    }
    bool has_actual_owner() const noexcept { return bool(group_) || bool(gpu_) || bool(emote_) || bool(child_); }
    bool deep_domain() const noexcept { return deep_domain_; }
    void set_deep_domain(bool value) noexcept { deep_domain_=value; }
    std::shared_ptr<LayerGroupOwner> actual_group() const noexcept { return group_; }
    std::shared_ptr<LayerGpuOwner> actual_gpu() const noexcept { return gpu_; }
    std::shared_ptr<LayerEmoteOwner> actual_emote() const noexcept { return emote_; }
    std::shared_ptr<LayerOwnedChild> actual_object() const {
        if (group_) return group_;
        if (gpu_) return gpu_;
        if (emote_) return emote_;
        if (child_) return child_;
        throw std::logic_error("legacy binding has no registered actual subtype object");
    }
private:
    std::optional<LayerPropertyBanks> legacy_;
    std::shared_ptr<LayerPropertyChild> child_;
    std::shared_ptr<LayerGpuOwner> gpu_;
    std::shared_ptr<LayerEmoteOwner> emote_;
    std::shared_ptr<LayerGroupOwner> group_;
    bool group_current_only_ = false;
    OrdinaryLayerProducer producer_=OrdinaryLayerProducer::coordinator;
    std::string key_;
    bool deep_domain_=false;
};
// This is the existing Runtime binding map's replacement value type, not a
// second registry. The actual wrapper lookup key stays its logical Scene ID.
using ActualLayerEntries = std::map<SceneNodeId,ActualLayerBinding>;
inline std::shared_ptr<LayerOwnedChild> actual_layer_object(const ActualLayerEntries& entries, SceneNodeId id) {
    const auto entry=entries.find(id);
    return entry==entries.end() ? nullptr : entry->second.actual_object();
}
} // namespace selenis
