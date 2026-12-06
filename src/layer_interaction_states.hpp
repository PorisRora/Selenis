// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/scene.hpp"
#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace selenis::detail {
// Runtime owns each candidate independently. References and iterators remain
// local to a phase that does not insert or erase identities; publication swaps
// the complete state. Compact keys avoid probing the much larger state values.
template<class T> class LayerInteractionStates {
public:
    using value_type = std::pair<SceneNodeId, T>;
    using iterator = typename std::vector<value_type>::iterator;
    using const_iterator = typename std::vector<value_type>::const_iterator;

    LayerInteractionStates() = default;
    LayerInteractionStates(const LayerInteractionStates& other) {
        if (other.empty()) return;
        // The common candidate adds one identity. Charge both spare capacities.
        const auto capacity = other.size() < values_.max_size()
            ? other.size() + 1 : other.size();
        values_.reserve(capacity);
        keys_.reserve(capacity);
        values_.assign(other.begin(), other.end());
        keys_.assign(other.keys_.begin(), other.keys_.end());
    }
    LayerInteractionStates& operator=(const LayerInteractionStates& other) {
        if (this != &other) { LayerInteractionStates candidate(other); swap(candidate); }
        return *this;
    }
    LayerInteractionStates(LayerInteractionStates&&) noexcept = default;
    LayerInteractionStates& operator=(LayerInteractionStates&&) noexcept = default;

    iterator begin() noexcept { return values_.begin(); }
    iterator end() noexcept { return values_.end(); }
    const_iterator begin() const noexcept { return values_.begin(); }
    const_iterator end() const noexcept { return values_.end(); }
    std::size_t size() const noexcept { return values_.size(); }
    bool empty() const noexcept { return values_.empty(); }
    std::size_t storage_bytes() const {
        const auto values = values_.capacity() * sizeof(value_type);
        const auto keys = keys_.capacity() * sizeof(SceneNodeId);
        if (keys > std::numeric_limits<std::size_t>::max() - values)
            throw std::length_error("interaction state storage overflow");
        return values + keys;
    }
    iterator find(SceneNodeId id) noexcept {
        const auto key = std::lower_bound(keys_.begin(), keys_.end(), id);
        return key == keys_.end() || *key != id ? end() : begin() + (key - keys_.begin());
    }
    const_iterator find(SceneNodeId id) const noexcept {
        const auto key = std::lower_bound(keys_.begin(), keys_.end(), id);
        return key == keys_.end() || *key != id ? end() : begin() + (key - keys_.begin());
    }
    std::size_t count(SceneNodeId id) const noexcept { return find(id) != end(); }
    T& at(SceneNodeId id) {
        const auto found = find(id);
        if (found == end()) throw std::out_of_range("interaction identity missing");
        return found->second;
    }
    const T& at(SceneNodeId id) const {
        const auto found = find(id);
        if (found == end()) throw std::out_of_range("interaction identity missing");
        return found->second;
    }
    template<class... Args> std::pair<iterator, bool> emplace(SceneNodeId id, Args&&... args) {
        const auto key = std::lower_bound(keys_.begin(), keys_.end(), id);
        const auto index = key - keys_.begin();
        if (key != keys_.end() && *key == id) return {begin() + index, false};
        // Materialize before reserve: arguments may refer to an existing value.
        T value(std::forward<Args>(args)...);
        if (size() == values_.max_size() || size() == keys_.max_size())
            throw std::length_error("interaction state count exceeded");
        const auto needed = size() + 1;
        if (needed > values_.capacity() || needed > keys_.capacity()) {
            const auto bound = std::min(values_.max_size(), keys_.max_size());
            const auto capacity = std::max(needed, size() <= bound / 2 ? size() * 2 : needed);
            values_.reserve(capacity);
            keys_.reserve(capacity);
        }
        // After both reserves, aligned insertion cannot allocate or throw.
        static_assert(std::is_nothrow_move_constructible_v<value_type>);
        static_assert(std::is_nothrow_move_assignable_v<value_type>);
        keys_.insert(keys_.begin() + index, id);
        return {values_.emplace(begin() + index, id, std::move(value)), true};
    }
    T& operator[](SceneNodeId id) { return emplace(id).first->second; }
    iterator erase(iterator found) noexcept {
        const auto index = found - begin();
        keys_.erase(keys_.begin() + index);
        return values_.erase(found);
    }
    std::size_t erase(SceneNodeId id) noexcept {
        const auto found = find(id);
        if (found == end()) return 0;
        erase(found);
        return 1;
    }
    // Plan a local edit only when the admitted bank has space after removal.
    // Larger changes can still build a replacement without touching this bank.
    bool can_place(const LayerInteractionStates& writes,
                   const std::vector<SceneNodeId>& removed) const noexcept {
        auto count = size();
        for (const auto id : removed) count -= this->count(id);
        for (const auto& row : writes) {
            if (!this->count(row.first)) ++count;
        }
        return count <= values_.capacity() && count <= keys_.capacity();
    }
    void place(LayerInteractionStates& writes, const std::vector<SceneNodeId>& removed,
               std::vector<T>& retired) noexcept {
        // The serial caller supplies disjoint identity sets and retirement
        // storage before it commits Scene, names and event holders.
        if (!can_place(writes, removed) || retired.capacity() - retired.size() < removed.size())
            std::terminate();
        for (const auto id : removed) {
            const auto found = find(id);
            if (found == end()) continue;
            retired.push_back(std::move(found->second));
            erase(found);
        }
        for (auto& row : writes) {
            const auto found = find(row.first);
            if (found == end()) emplace(row.first, std::move(row.second));
            else std::swap(found->second, row.second);
        }
    }
    void clear() noexcept {
        std::vector<value_type>().swap(values_);
        std::vector<SceneNodeId>().swap(keys_);
    }
    void swap(LayerInteractionStates& other) noexcept {
        values_.swap(other.values_);
        keys_.swap(other.keys_);
    }
private:
    std::vector<value_type> values_;
    std::vector<SceneNodeId> keys_;
};
} // namespace selenis::detail
