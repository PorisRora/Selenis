// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "contracts.hpp"
#include "owned_callback.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace selenis {
enum class LayerEventType : unsigned { click, rollover, rollout, dragin, drag, dragout };
enum class LayerEventMode { init, reset, enable, disable };
struct OwnedLayerListener {
    ScriptTag tag;
    bool penetration = false;
    OwnedEventCallback callback; // Empty uses the original full tag dispatcher.
};
struct LayerEventNodeState {
    std::array<bool, 6> callback_present{};
    std::array<bool, 6> enabled{{true, true, true, true, true, true}};
    bool previous_hit = false;
    bool draggable = false;
    Point drag_start{-1, -1};
    Point layer_start{}; // Project default; native initial layer position unproven.
};
struct LayerEventValue {
    std::array<std::shared_ptr<const OwnedLayerListener>, 6> callbacks;
    LayerEventNodeState state;
};
class LayerEventHolder;
class LayerEventRegistry;
class LayerEventAssignmentRetirement;
class LayerEventEdit final {
public:
    LayerEventEdit();
    ~LayerEventEdit();
    LayerEventEdit(const LayerEventEdit&) = delete;
    LayerEventEdit& operator=(const LayerEventEdit&) = delete;
    LayerEventEdit(LayerEventEdit&&) noexcept;
    LayerEventEdit& operator=(LayerEventEdit&&) noexcept;
    bool committed() const noexcept;
    // Retired values/captures remain leased until the embedding's safe point.
    void retire() noexcept;
private:
    friend class LayerEventHolder;
    friend class LayerEventRegistry;
    struct Data;
    std::shared_ptr<Data> data_;
};
class LayerEventAssignmentRetirement final {
public:
    LayerEventAssignmentRetirement() = default;
    LayerEventAssignmentRetirement(const LayerEventAssignmentRetirement&) = delete;
    LayerEventAssignmentRetirement& operator=(const LayerEventAssignmentRetirement&) = delete;
    LayerEventAssignmentRetirement(LayerEventAssignmentRetirement&&) noexcept = default;
    LayerEventAssignmentRetirement& operator=(LayerEventAssignmentRetirement&&) noexcept = default;
    bool empty() const noexcept { return count_ == 0; }
    void retire() noexcept;
private:
    friend class LayerEventHolder;
    std::array<LayerEventEdit, 8> edits_;
    unsigned count_ = 0;
};

// Property-owned event/history/drag state. Wrapper nodes and held property
// aliases retain one cell; Stage gate bits remain in Runtime. Read/staging
// leases never clone a target. clone() explicitly copies all six targets, then
// modes/history/origins, into a new cell.
class LayerEventHolder final {
public:
    static constexpr std::size_t maximum_payload_bytes = 4 * 1024 * 1024;
    static constexpr std::size_t maximum_retained_values = 256;
    LayerEventHolder();
    ~LayerEventHolder();
    LayerEventHolder(const LayerEventHolder&) = delete;
    LayerEventHolder& operator=(const LayerEventHolder&) = delete;
    std::uint64_t revision() const noexcept;
    bool mutation_active() const noexcept;
    std::shared_ptr<const LayerEventValue> read() const noexcept;
    bool same_owner(const LayerEventHolder& other) const noexcept;
    // Charge once per unique holder, not once per node alias. Includes retained
    // prepared/retired value metadata; arbitrary capture RSS is not inferred.
    std::size_t payload_bytes(std::size_t maximum = maximum_payload_bytes) const;
    // Process-wide saturating upper sum of declared event metadata allocations,
    // including prepared values and capacity growth. Not live usage or a quota.
    // Releases never increase usage; UINT64_MAX disables delta-based proofs.
    static std::uint64_t cumulative_metadata_growth() noexcept;
    std::shared_ptr<LayerEventHolder> clone() const;
    // Ordinary existing-receiver assignment: draggable precedes target copying;
    // each successful target replacement publishes before the next copy, and
    // modes/history/origins follow all six.
    // The caller retains old captures even if a later target copy throws.
    void assign_copy(const LayerEventHolder& source, LayerEventAssignmentRetirement& retirement);
    // Validates a private lease-copy candidate; no target copy occurs. Ordinary
    // native setter ordering, including prior-hit-before-copythrow, is separate.
    LayerEventEdit prepare(LayerEventValue value);
    bool can_commit(const LayerEventEdit& edit) const noexcept;
    bool commit(LayerEventEdit&& edit) noexcept;
    // Keep the exact immutable value of this cell for a composite rollback.
    LayerEventEdit stage_rollback() const;
    void rollback(LayerEventEdit&& state) noexcept;
private:
    friend class LayerEventRegistry;
    friend class LayerEventEdit;
    struct Data;
    std::shared_ptr<Data> data_;
    LayerEventEdit prepare_value(LayerEventValue value);
    bool commit_value(LayerEventEdit&& edit) noexcept;
    std::size_t payload_with(const LayerEventValue* extra, std::size_t weak_capacity,
                             std::size_t maximum) const;
};
} // namespace selenis
