// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/layer_group_owner.hpp"
#include "selenis/surface_source_owner.hpp"
#include "selenis/actual_group_projection_bridge.hpp"
#include <exception>
#include <functional>
#include <limits>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <vector>
#include <utility>

namespace selenis {
// Effectful consumer of already constructed, registered actual objects. This
// class deliberately has no fallback from a Scene node, supplier or backlink
// to a fabricated Group receiver. Runtime's registry supplies that receiver.
class ActualGroupConsumers final {
public:
    struct RetirementPeak {
        std::size_t surface_tokens=0, publication_tokens=0, leaf_views=0;
        std::size_t wrapper_bytes=0;
        std::size_t declared_token_bytes=0;
    };
    using Admit = std::function<void(const RetirementPeak&,const LayerGroupSurfaceEdit*,
                                    const LayerGroupPublication*)>;
    using NextChild = std::function<LayerPropertyView(const std::shared_ptr<LayerOwnedChild>&)>;
    using NextOrder = std::function<std::vector<std::shared_ptr<LayerOwnedChild>>(const std::shared_ptr<LayerGroupOwner>&)>;
    explicit ActualGroupConsumers(Admit admit) : admit_(std::move(admit)) {
        if (!admit_) throw std::invalid_argument("actual Group consumer requires retirement peak admission");
    }
    void set_surface(const std::shared_ptr<LayerGroupOwner>& receiver, SurfaceSource source,
                     ActualGroupProjectionBridge* projection = nullptr) {
        if (!receiver) throw std::invalid_argument("actual Group SetSurface receiver is absent");
        room(surfaces_);
        auto edit=receiver->prepare_surface(std::move(source));
        const auto bytes=edit.declared_metadata_bytes();
        if (bytes>std::numeric_limits<std::size_t>::max()-token_bytes_)
            throw std::length_error("Group surface token metadata overflow");
        admit_(peak(),&edit,nullptr); // Trusted budget service; no Lua/provider/reentry.
        if (projection) projection->prepare_surface(receiver,edit);
        if (!receiver->can_commit_surface(edit)) throw std::logic_error("actual Group surface edit became stale");
        if (!receiver->commit_surface(std::move(edit))) std::terminate();
        token_bytes_+=bytes;
        surfaces_.push_back(std::move(edit)); // Capacity admitted before publication.
        if (projection) projection->commit_prepared();
    }
    void publish_next(const std::shared_ptr<LayerGroupOwner>& receiver,const NextChild& subtype,
                      ActualGroupProjectionBridge* projection = nullptr,const NextOrder& order={}) {
        if (!receiver || !subtype) throw std::invalid_argument("Group NEXT requires its actual subtype publisher");
        std::set<const void*> path; std::size_t visited=0;
        publish(receiver,subtype,path,visited,projection,order);
    }
    RetirementPeak peak() const noexcept {
        return {surfaces_.size(),publications_.size(),leaf_views_.size(),
            surfaces_.capacity()*sizeof(LayerGroupSurfaceEdit)
            +publications_.capacity()*sizeof(LayerGroupPublication)
            +leaf_views_.capacity()*sizeof(LayerPropertyView),token_bytes_};
    }
    // Existing post-Slot, post-dispatch safe point only. Runtime first retires
    // the active execution leases and accounts old/candidate reconstruction.
    void retire() noexcept {
        surfaces_.clear(); publications_.clear(); leaf_views_.clear();
        token_bytes_=0;
    }
private:
    static constexpr std::size_t maximum_tokens=4096;
    template<class T> void room(std::vector<T>& values,std::size_t additions=1) {
        static_assert(std::is_nothrow_move_constructible<T>::value,
                      "retirement growth must move its already retained leases without failure");
        if (additions>maximum_tokens || values.size()>maximum_tokens-additions)
            throw std::length_error("Group retirement exceeds its declared token bound");
        const auto needed=values.size()+additions;
        if (values.capacity()>=needed) return;
        // Credit old storage PLUS bounded candidate storage before allocation.
        // Declared capacity is counted here; allocator overhead is not an RSS contract.
        auto growth=peak(); growth.wrapper_bytes+=maximum_tokens*sizeof(T);
        admit_(growth,nullptr,nullptr);
        std::vector<T> candidate;
        candidate.reserve(needed);
        if (candidate.capacity()>maximum_tokens)
            throw std::length_error("Group retirement capacity exceeds its bound");
        auto actual=peak(); actual.wrapper_bytes+=candidate.capacity()*sizeof(T);
        admit_(actual,nullptr,nullptr);
        // An admission refusal or allocation failure has not changed live capacity
        // or leases. From here every move and swap is nonthrowing.
        for (auto& value : values) candidate.push_back(std::move(value));
        values.swap(candidate);
    }
    void publish(const std::shared_ptr<LayerGroupOwner>& receiver,const NextChild& subtype,
                 std::set<const void*>& path,std::size_t& visited,
                 ActualGroupProjectionBridge* projection,const NextOrder& order) {
        if (++visited>8192 || !path.insert(receiver->identity()).second)
            throw std::logic_error("actual Group NEXT hierarchy is cyclic or exceeds the traversal bound");
        // Exactly selected NEXT membership, in its real ordered map traversal.
        // A shared object reached twice is published twice; only active-path
        // cycles are refused. There is no CURRENT/NEXT union or global visited skip.
        // Runtime admits only protected ordinary image/solid subtype publishers.
        // No provider/Lua/reentry can mutate this selected named map mid-call.
        const auto consume=[&](const std::shared_ptr<LayerOwnedChild>& child) {
            if (const auto group=std::dynamic_pointer_cast<LayerGroupOwner>(child)) {
                publish(group,subtype,path,visited,projection,order);
            } else {
                if (++visited>8192) throw std::length_error("Group NEXT traversal exceeds its edge bound");
                room(leaf_views_,2);
                auto current=child->property(false);
                auto retained=peak(); if (current.valid()) ++retained.leaf_views;
                admit_(retained,nullptr,nullptr);
                // Retain the actual CURRENT before the effectful subtype call:
                // publishing NEXT and then throwing must not retire old CURRENT.
                if (current.valid()) leaf_views_.push_back(current);
                auto old=subtype(child); // Real subtype's bank/phase authority.
                if (old.valid() && !old.same_owner(current)) leaf_views_.push_back(std::move(old));
            }
        };
        if(order) { const auto children=order(receiver);for(const auto& child:children)consume(child); }
        else for(const auto& entry:receiver->named_children(true))consume(entry.second);
        room(publications_);
        auto edit=receiver->prepare_next_publication(); // Prepare parent AFTER its children.
        const auto bytes=edit.declared_metadata_bytes();
        if (bytes>std::numeric_limits<std::size_t>::max()-token_bytes_)
            throw std::length_error("Group publication token metadata overflow");
        admit_(peak(),nullptr,&edit);
        if (projection) projection->prepare_next(receiver,edit);
        if (!receiver->can_commit_next(edit)) throw std::logic_error("actual Group NEXT publication became stale");
        if (!receiver->commit_next(std::move(edit))) std::terminate();
        token_bytes_+=bytes;
        publications_.push_back(std::move(edit));
        if (projection) projection->commit_prepared();
        path.erase(receiver->identity());
    }
    Admit admit_;
    std::vector<LayerGroupSurfaceEdit> surfaces_;
    std::vector<LayerGroupPublication> publications_;
    std::vector<LayerPropertyView> leaf_views_;
    std::size_t token_bytes_=0;
};
} // namespace selenis
