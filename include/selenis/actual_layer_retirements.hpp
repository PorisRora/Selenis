// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/actual_layer_binding.hpp"
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace selenis {
// Retain the EXACT registry node, including the actual mutable wrapper/service/
// child memberships/warm aliases. A PropertyView alone cannot do this for a
// plain leaf or for a clone receiver with an original PropertyHolder backlink.
class ActualLayerRetirements final {
public:
    struct Peak { std::size_t nodes=0,wrapper_bytes=0,registry_node_bytes=0; };
    // Trusted combined budget preflight; no provider/Lua/reentry. The embedding
    // counts unique actual objects across live+retired nodes, and does not bill
    // PropertyOwners inner payload or R pixels twice. Node transfer has one map
    // value before and after removal; the callback applies that projected move.
    using Admit=std::function<void(const Peak&,const ActualLayerBinding*)>;
    explicit ActualLayerRetirements(Admit admit) : admit_(std::move(admit)) {
        if (!admit_) throw std::invalid_argument("actual registry retirement requires combined metadata admission");
    }
    bool remove(ActualLayerEntries& entries,SceneNodeId id) {
        const auto found=entries.find(id);
        if (found==entries.end()) return false;
        room();
        auto candidate=peak();++candidate.nodes;
        candidate.registry_node_bytes+=sizeof(ActualLayerEntries::value_type)+found->second.member_key().capacity();
        admit_(candidate,&found->second); // All refusal boundaries before extraction.
        nodes_.push_back(entries.extract(found)); // Reserved capacity, nonthrowing node move.
        return true;
    }
    Peak peak() const noexcept {
        std::size_t values=nodes_.size()*sizeof(ActualLayerEntries::value_type);
        for(const auto& node:nodes_) values+=node.mapped().member_key().capacity();
        return {nodes_.size(),nodes_.capacity()*sizeof(Node),values};
    }
    // Existing post-Slot/post-dispatch safe point only. Other wrappers, frame
    // maps and getter leases own their actual references independently. In
    // particular Group property views retain their original backlink through
    // group_lease_, including the banks of a true clone. Keeping retired nodes
    // because of shared property counts makes two retired aliases keep each
    // other alive forever; it also keeps a clone receiver alive when the only
    // surviving view actually belongs to the original PropertyHolder.
    void retire() noexcept {
        nodes_.clear();
    }
    template<class Visitor> void for_each_binding(Visitor&& visit) const {
        for (const auto& node:nodes_) visit(node.mapped());
    }
private:
    using Node=ActualLayerEntries::node_type;
    static constexpr std::size_t maximum_nodes=8192;
    void room() {
        static_assert(std::is_nothrow_move_constructible<Node>::value,
                      "retained registry nodes must move without an effectful failure");
        if (nodes_.size()==maximum_nodes)
            throw std::length_error("actual registry retirement exceeds its node bound");
        if (nodes_.capacity()>nodes_.size()) return;
        auto bound=peak();bound.wrapper_bytes+=maximum_nodes*sizeof(Node);
        admit_(bound,nullptr); // Old capacity PLUS bounded candidate before allocate.
        std::vector<Node> candidate;candidate.reserve(nodes_.size()+1);
        if (candidate.capacity()>maximum_nodes)
            throw std::length_error("actual registry retirement capacity exceeds its bound");
        auto actual=peak();actual.wrapper_bytes+=candidate.capacity()*sizeof(Node);
        admit_(actual,nullptr);
        for (auto& node:nodes_) candidate.push_back(std::move(node));
        nodes_.swap(candidate);
    }
    Admit admit_;
    std::vector<Node> nodes_;
};
} // namespace selenis
