// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace selenis::detail {
// Call-local identity accounting. Preserve first-seen order at the caller
// without allocating a tree node for every texture or render target.
class BorrowedPointerSet {
public:
    std::size_t size() const noexcept { return count_ + has_null_; }

    bool insert(const void* value) {
        if (!value) {
            if (has_null_) return false;
            has_null_ = true;
            return true;
        }
        if (table_.empty()) {
            for (std::size_t i = 0; i < count_; ++i)
                if (small_[i] == value) return false;
            if (count_ < small_.size()) {
                small_[count_++] = value;
                return true;
            }
            grow(4 * small_.size());
        }
        auto slot = find_slot(table_, value);
        if (table_[slot]) return false;
        if (count_ >= table_.size() / 2) {
            if (table_.size() > table_.max_size() / 2)
                throw std::length_error("render identity table size overflow");
            grow(2 * table_.size());
            slot = find_slot(table_, value);
        }
        table_[slot] = value;
        ++count_;
        return true;
    }
private:
    using Table = std::vector<const void*>;
    std::array<const void*, 8> small_;
    Table table_;
    std::size_t count_ = 0;
    bool has_null_ = false;

    static std::size_t find_slot(const Table& table, const void* value) noexcept {
        auto hash = reinterpret_cast<std::uintptr_t>(value);
        hash ^= hash >> 4;
        hash *= std::uintptr_t(0x9e3779b1u);
        hash ^= hash >> 16;
        const auto mask = table.size() - 1;
        auto slot = std::size_t(hash) & mask;
        while (table[slot] && table[slot] != value) slot = (slot + 1) & mask;
        return slot;
    }
    void grow(std::size_t capacity) {
        Table next(capacity, nullptr);
        if (table_.empty()) {
            for (std::size_t i = 0; i < count_; ++i) next[find_slot(next, small_[i])] = small_[i];
        } else {
            for (const auto* value : table_) if (value) next[find_slot(next, value)] = value;
        }
        table_.swap(next);
    }
};
} // namespace selenis::detail
