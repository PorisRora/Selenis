// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "scene.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace selenis {
enum class LayerTweenProperty { left, top, xscale, yscale, alpha, rotate };
// These numbers are published in portable layer timelines. Append new selectors.
enum class LayerTweenEase {
    linear = 0, easeout_quad = 1, easeout_bounce = 2,
    easeout_quart = 3, easein_quart = 4, easein_quad = 5,
    easeout_sine = 6, easeinout_sine = 7, easeinout_quad = 8,
    easeout_back = 9, easeout_cubic = 10, easein_back = 11,
    easein_cubic = 12, easeinout_cubic = 13, easeinout_quart = 14,
    easein_quint = 15, easeout_quint = 16, easeinout_quint = 17,
    easein_expo = 18, easeout_expo = 19, easeinout_expo = 20,
    easein_circ = 21, easeout_circ = 22, easeinout_circ = 23,
    easein_sine = 24, easeinout_back = 25, easein_elastic = 26,
    easeout_elastic = 27, easeinout_elastic = 28, easein_bounce = 29,
    easeinout_bounce = 30, native_default = 31,
    none = linear
};
enum class LayerTweenCompletionAction { none, release_sync, delete_target, event };
enum class LayerTweenRegistrationPhase { reserved, active };
struct LayerTweenRegistration {
    std::uint64_t id = 0;
    SceneNodeId target = scene_root; // Current real child; not the registration ID.
    LayerTweenProperty property = LayerTweenProperty::left;
    LayerTweenRegistrationPhase phase = LayerTweenRegistrationPhase::reserved;
    bool paused = false, finishing = false;
    std::uint32_t pause_time = 0;
    std::size_t segment_index = 0, segments = 0;
    bool group = false; // Explicit registered Tween versus outer Queue kind.
};

// The captured expanded block selects exactly one action: sync, delete, event.
LayerTweenCompletionAction layer_tween_completion_action(const ScriptTag& tag);

struct LayerTweenRequest {
    LayerTweenProperty property = LayerTweenProperty::left;
    LayerTweenEase ease = LayerTweenEase::linear;
    float from = 0, to = 0; // Bounded command units: coordinates, scale %, raw alpha.
    std::uint32_t duration_ms = 0, delay_ms = 0;
    std::int32_t loop = 0, yoyo = 0; // Additional traversals; -1 is unbounded.
    std::uint32_t loop_delay_ms = 0; // Between traversals, separate from initial delay.
    // Owned expanded source block. One sync/delete/event action runs after
    // value publication; event completion uses the common dispatch path.
    // No Lua closure, runtime pointer or callback is retained by this component.
    std::optional<ScriptTag> completion = {};
    bool completion_bypass = false;
    // Internal native fade producer supplies actual alpha values, not 0..255 command units.
    bool normalized_alpha = false;
};

// Bounded extraction from a lytween tag. Mainline validates the whole tag and
// resolves an existing ordinary target; this helper never creates a layer.
// Missing from/to/time/delay are zero. Present time overrides msec, even if invalid.
// Durations/delays are nonnegative int32 ms, including zero-duration repeats.
// Present loop overrides repeat and suppresses yoyo; repeat also suppresses yoyo.
// Counts are -1 or nonnegative int32. All 31 GeneralEase names are supported.
// x/y/zoom/alpha/rotate/xscale/yscale/sys are inert wrapper metadata, not aliases.
// With no selected sync/delete/file/label action, function/handler require a
// paired nonempty function and exact calllua handler;
// the complete bounded expanded tag is owned rather than discarded as metadata.
LayerTweenRequest prepare_layer_tween_request(const ScriptTag& tag, bool completion_bypass = false);

class LayerTimeline;
// Owned Queue authority, independent of unrelated tracks or owner revisions.
// Retain after publishing its endpoint, then resume only after its action was
// attempted. A discarded transaction leaves the token valid. Finish/Cancel or
// a newer continuation of this Queue invalidates it. No raw owner is retained.
class LayerTweenContinuation final {
public:
    bool valid() const noexcept { return queue_id_ != 0 && !owner_.expired(); }
    std::uint64_t queue_id() const noexcept { return queue_id_; }
    std::uint64_t authority() const noexcept { return authority_; }
private:
    friend class LayerTimeline;
    std::weak_ptr<const unsigned char> owner_;
    std::uint64_t queue_id_ = 0, authority_ = 0;
};

struct LayerTweenSample {
    SceneNodeId target = scene_root;
    LayerTweenProperty property = LayerTweenProperty::left;
    float value = 0; // Interpolated raw command units, without scale/alpha division.
    // Separately interpolated float-normalized endpoints: scale /100, alpha
    // /255, coordinates unchanged. Feed this to a display-object setter once.
    // value and display_value can have different rounding; do not double-scale.
    float display_value = 0;
    bool completed = false;
    // Present only with the final natural/Finish endpoint, never admission or
    // intermediate repeats. Copy the shared snapshot before commit, which
    // destroys samples(); consume only the retained copy after publication.
    std::shared_ptr<const ScriptTag> completion = {};
    bool completion_bypass = false;
    std::optional<LayerTweenContinuation> continuation;
};

// One Queue child retains its own setter identity and completion block. The
// outer Queue is reported to every participating owner, so Finish/Cancel by
// any participant operates on the remaining Queue, not a target-local subset.
struct LayerTweenChild {
    SceneNodeId target = scene_root;
    LayerTweenRequest request;
};

struct LayerTimelineLimits {
    std::size_t max_tracks = 4096;
    // Admission reserves each track's worst update fanout, including delays.
    // Singles/legacy sequences charge one. Groups charge their longest run of
    // no-action children plus its following action endpoint, or the tail run.
    // Whole group charges remain until retirement, including consumed prefixes.
    std::size_t max_samples = 4096;
    // Aggregate owned requests in live sequences; singles use only track/sample
    // limits. Whole lists stay charged until finish, cancel or natural retirement.
    std::size_t max_sequence_segments = 4096;
};

// Move-only reservation. Discard rolls back tracks, deadlines and clock.
// Tokens and owner must be used/destroyed on the owner's construction thread.
class LayerTimelineUpdate final {
public:
    LayerTimelineUpdate();
    ~LayerTimelineUpdate();
    LayerTimelineUpdate(LayerTimelineUpdate&&) noexcept;
    LayerTimelineUpdate& operator=(LayerTimelineUpdate&&) noexcept;
    LayerTimelineUpdate(const LayerTimelineUpdate&) = delete;
    LayerTimelineUpdate& operator=(const LayerTimelineUpdate&) = delete;
    bool valid() const noexcept;
    const std::vector<LayerTweenSample>& samples() const noexcept;
    // Receipt for one actual single Tween or outer Queue admission. A candidate is queryable only
    // after commit; discarding the reservation does not consume this ID.
    std::optional<std::uint64_t> created_registration() const noexcept;
    // Includes every owner to which a live outer Queue was reported, even a
    // child already consumed by that Queue. Used for real lifetime bookkeeping.
    bool owns_target(SceneNodeId target) const noexcept;

private:
    friend class LayerTimeline;
    friend class PortableLayerTimelineAccess;
    struct Data;
    std::unique_ptr<Data> data_;
};

// Original serial value/timing component, with no Scene, Lua or IO mutation.
// Mainline owns target lifetime, current/next setters, tick order and geometry.
// Stable IDs must never be reused for a replacement. Flip alone is not cancel.
class LayerTimeline final {
public:
    static constexpr std::size_t maximum_tracks = 4096;
    static constexpr std::size_t maximum_samples = 4096;
    static constexpr std::size_t maximum_sequence_segments = 4096;
    static constexpr std::size_t maximum_segments_per_sequence = 256;
    // Aggregate logical owned tag bytes plus tag/field value storage. Allocator
    // bookkeeping is excluded; per-tag count/text bounds match ingress storage
    // bounds without reinterpreting expanded dollar bytes or native Lua lines.
    static constexpr std::size_t maximum_completion_bytes = 4 * 1024 * 1024;
    // Bridge bounds on wrapper reports, including IDs already retired globally.
    static constexpr std::size_t maximum_registration_owners = 4096;
    static constexpr std::size_t maximum_registration_memberships = 65536;
    explicit LayerTimeline(LayerTimelineLimits limits = {});
    ~LayerTimeline();
    LayerTimeline(const LayerTimeline&) = delete;
    LayerTimeline& operator=(const LayerTimeline&) = delete;
    LayerTimeline(LayerTimeline&&) = delete;
    LayerTimeline& operator=(LayerTimeline&&) = delete;

    // Emits from immediately, before the track's first tick anchors its clock.
    // Independent ordinary singles may share a setter. Each keeps its own
    // registration, clock and completion. Samples use stable admission order;
    // this Bridge policy does not reproduce the native unordered manager's
    // container iteration. Overlap with owned sequences/Queues still rejects.
    LayerTimelineUpdate stage_schedule(SceneNodeId target, const LayerTweenRequest& request);
    // Owns a nonempty list of at most 256 segments for one target/property.
    // All requests validate before reservation; infinite loop/yoyo segments
    // are unsupported. One list
    // owns one track and emits at most one sample per tick. Caller changes to
    // the vector cannot alter it. A one-element finite list has single timing.
    // Fixed Queue Execute dispatches the next child with the same now on child
    // completion. Its lazy start anchors now+delay, not the previous deadline;
    // late frames never replay elapsed future segments. This component emits
    // the final same-property setter value once per tick: next from at a segment
    // boundary, including a new zero-duration segment at now==start.
    // Full native group ownership and intermediate callback ordering are unknown.
    // Zero duration and finite repeat/yoyo keep stage_schedule's segment rules;
    // completed means the whole sequence is done, not an intermediate endpoint.
    // Completion-bearing segments are explicitly unsupported: intermediate
    // callback/Queue ordering has not been established for the owned sequence.
    LayerTimelineUpdate stage_schedule_sequence(
        SceneNodeId target, const std::vector<LayerTweenRequest>& requests);
    // Ordered ordinary Queue. Each child has independent units, target and
    // lazy clock. Same-now dispatch writes the old child's endpoint/completion
    // before the next child's first sample. Only the first from is published at
    // admission. Arbitrary callback reentrancy remains a Runtime boundary.
    LayerTimelineUpdate stage_schedule_group(const std::vector<LayerTweenChild>& children);
    // Action-bearing Queue children stop at the published endpoint. This
    // continuation samples only that Queue with its original now, or continues
    // ordered Finish; it never re-ticks unrelated tracks. Stale/foreign tokens
    // reject before mutation. The Runtime owns action attempts/error recovery.
    bool can_continue(const LayerTweenContinuation& token) const noexcept;
    LayerTimelineUpdate stage_continue(const LayerTweenContinuation& token);
    // uint32 milliseconds, monotonic while tracks live. Wrap rejects. Zero is
    // the native uninitialized start sentinel, so tick 0 can reanchor later.
    LayerTimelineUpdate stage_advance(std::uint32_t now);
    // Completes all tracks owned by this nonzero ID, without ticking. Emits
    // stored raw/normalized endpoints; preserves other tracks and their clock.
    // A finite odd remaining yoyo count selects current from; otherwise current to.
    // A sequence finishes at its last segment's endpoint with that same parity;
    // intermediate segments do not emit or invoke callbacks during Finish.
    // A valid ID with no tracks is an empty transaction. Discard changes nothing.
    LayerTimelineUpdate stage_finish(SceneNodeId target);
    LayerTimelineUpdate stage_cancel(SceneNodeId target);
    // Real globally registered singles and heterogeneous outer Queues. The
    // legacy sequence helper remains unregistered; Queue children have no
    // separate IDs and are never fabricated as individual manager activities.
    std::optional<LayerTweenRegistration> query_registration(std::uint64_t id) const;
    // Live global Tween/outer-Queue IDs reported to this wrapper, including
    // consumed Queue children. Value snapshots never tick or call out.
    std::vector<std::uint64_t> registration_ids(SceneNodeId target) const;
    // Actual wrapper ReportTween tree: copies retain the SAME uint32 IDs in an
    // independent membership container. Retired global IDs remain until that
    // receiver's Finish/Cancel/assignment, and never become new Tween objects.
    std::vector<std::uint64_t> reported_registration_ids(SceneNodeId owner) const;
    // Wrappers that currently own a Report tree, including completed IDs.
    std::vector<SceneNodeId> reported_owners() const;
    // Replaces only destination membership, including an empty source. The old
    // destination activities, captured setters, deadlines and pause authority
    // remain unchanged. Mainline publishes its actual wrapper copy jointly.
    LayerTimelineUpdate stage_copy_registrations(SceneNodeId source, SceneNodeId destination);
    // Live immutable Report-tree footprint, including declared tree/control
    // allowances. Readable during a reservation; never includes its candidate.
    std::size_t reported_registration_metadata_bytes() const;
    // Pure idle preflight for the EXTRA copy candidate: Data/Track storage,
    // full Report-tree copy and worst replacement-set overlap. Mainline admits
    // this together with live reports and its other simultaneous candidates
    // BEFORE stage_copy_registrations. This is declared storage, not process RSS.
    std::size_t registration_copy_preparation_bytes(SceneNodeId source, SceneNodeId destination) const;
    // Missing/zero returns an invalid empty token without taking a reservation.
    // Existing ID cancels the whole Queue, with no samples or completion action.
    LayerTimelineUpdate stage_cancel_registration(std::uint64_t id);
    // Empty isolated candidate only. Preserves the live Queue ID high-water
    // mark so a Runtime replacement cannot reissue an external numeric ID.
    void prepare_registration_adoption(const LayerTimeline& live);
    // A composite operation can retain the exact clock, registrations and
    // continuation owner across several normally committed timeline edits.
    LayerTimelineUpdate stage_rollback() const;
    void rollback(LayerTimelineUpdate&& state) noexcept;
    // Bounded batch for actual retired IDs; does not infer a subtree or name.
    LayerTimelineUpdate stage_cancel(const std::vector<SceneNodeId>& targets);
    // Actual receiver destruction only, proven by the mainline's weak object
    // lease. Placement removal alone is not retirement. Also retires activities
    // whose captured setter is expired even after membership assignment.
    LayerTimelineUpdate stage_retire_targets(const std::vector<SceneNodeId>& targets);
    LayerTimelineUpdate stage_clear();

    // Preflight before the caller publishes Scene/current/next. The reservation
    // blocks other timeline mutations. Valid same-thread commit never allocates.
    // Invalid/foreign/wrong-thread commit returns false and leaves both intact.
    bool can_commit(const LayerTimelineUpdate& update) const noexcept;
    bool commit(LayerTimelineUpdate&& update) noexcept;
    std::size_t size() const;
    // Pure owning capacity charge at an idle boundary; no DTO/export/advance.
    // Report trees include declared link/control allowances; legacy capacities
    // still exclude allocator bookkeeping. This is not a process RSS ceiling.
    std::size_t metadata_bytes() const;
    std::optional<std::uint32_t> clock() const;
    bool has_staged_update() const;

private:
    friend class LayerTimelineUpdate;
    friend class PortableLayerTimelineAccess;
    struct Impl;
    void require_thread() const;
    void require_idle() const;
    LayerTimelineUpdate reserve(std::unique_ptr<LayerTimelineUpdate::Data> data);
    LayerTimelineUpdate stage_cancel_impl(const std::vector<SceneNodeId>& targets, bool retired);
    LayerTweenContinuation continuation(std::uint64_t queue, std::uint64_t authority) const;
    std::shared_ptr<Impl> impl_;
};
} // namespace selenis
