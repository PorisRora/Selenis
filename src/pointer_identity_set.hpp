// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace selenis::detail {
// Bounded scratch for first-seen identity accounting. Keeps the caller's
// traversal/error order, never allocates and never retains an owning lease.
template<std::size_t Maximum>
class PointerIdentitySet {
    static constexpr std::size_t capacity = Maximum * 2;
    static_assert(Maximum && (capacity & (capacity - 1)) == 0);
    std::array<const void*, capacity> slots_;
    std::size_t mask_=1, maximum_=Maximum;
    std::size_t size_ = 0;
public:
    explicit PointerIdentitySet(std::size_t maximum=Maximum) : maximum_(maximum) {
        if (maximum>Maximum) throw std::length_error("identity scratch exceeds its owner bound");
        while (mask_+1<maximum*2) mask_=mask_*2+1;
        // Initialize only the admitted prefix; small rosters must not clear
        // the entire hard-limit workspace on every accounting query.
        std::fill_n(slots_.begin(),mask_+1,nullptr);
    }
    bool insert(const void* pointer) {
        if (!pointer) return false;
        auto hash = reinterpret_cast<std::uintptr_t>(pointer);
        hash ^= hash >> 4;
        hash *= std::uintptr_t(0x9e3779b1u);
        hash ^= hash >> 16;
        auto slot = std::size_t(hash) & mask_;
        while (slots_[slot]) {
            if (slots_[slot] == pointer) return false;
            slot = (slot + 1) & mask_;
        }
        if (size_ == maximum_) throw std::length_error("identity accounting exceeds its owner bound");
        slots_[slot] = pointer;
        ++size_;
        return true;
    }
};
}
