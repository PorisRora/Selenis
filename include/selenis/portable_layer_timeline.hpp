// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_timeline.hpp"
#include "portable_scene.hpp"
#include <map>

namespace selenis {
struct PortableLayerTweenChild {
    PortableSceneNodeId target = 0;
    LayerTweenRequest request;
};
struct PortableLayerTweenTrack {
    PortableSceneNodeId target = 0;
    // Current endpoints and remaining repeats, including any committed yoyo swap.
    LayerTweenRequest request;
    float display_from = 0, display_to = 0;
    std::uint32_t start = 0, end = 0;
    // Owns the complete original list, including earlier admitted segments.
    std::vector<LayerTweenRequest> sequence;
    std::uint32_t segment_index = 0;
    // v2 IDs belong to this archive's activity catalog, never a live Queue ID.
    std::uint64_t id = 0;
    bool group = false, paused = false, finishing = false;
    std::uint32_t pause_time = 0;
    std::vector<PortableLayerTweenChild> children;
    // v2/v3 record the outer Queue phase. v4 also explicitly records a real
    // registered single (group=false, no sequence); legacy sequence objects
    // remain unregistered. Old v1..3 bytes retain their exact layout.
    std::optional<LayerTweenRegistrationPhase> registration_phase;
};
struct PortableLayerTimelineState {
    // Version 1 keeps its one-byte ease token. Known values are 0/1/2/3/4/5/6/7/8/9/10/11;
    // older readers reject an unknown appended curve token rather than losing it.
    // v5 admits ordered independent singles sharing a setter. It reuses v4's
    // field layout; exporters select it only when this capability is needed.
    static constexpr std::uint32_t current_version = 5;
    std::uint32_t version = current_version;
    std::optional<std::uint32_t> clock;
    std::vector<PortableLayerTweenTrack> tracks;
    // v4 explicit actual wrapper reports. IDs reference registered track.id or the
    // dense retired range tracks.size()+1 .. tracks.size()+retired_registrations.
    // They are archive identities, never process-global live numeric IDs.
    std::uint32_t retired_registrations = 0;
    std::map<PortableSceneNodeId, std::vector<std::uint64_t>> reported_registrations;
};
struct PortableLayerTimelineLimits {
    static constexpr std::size_t maximum_payload_bytes = 1024 * 1024;
    std::size_t payload_bytes = maximum_payload_bytes;
    LayerTimelineLimits timeline;
};
// Process-local maps for the joint archive assembler. Neither tokens nor weak
// owners are wire values. Import tokens become usable only after update commit.
struct PortableLayerTimelineCaptureBindings { std::map<std::uint64_t,std::uint64_t> queues; };
struct PortableLayerTimelineImportBindings {
    std::map<std::uint64_t,LayerTweenContinuation> continuations;
    // Registered Tween/Queue or retired archive ID -> fresh actual uint32 ID.
    std::map<std::uint64_t,std::uint64_t> queues;
    // Process-local lease of the actual paused imported Track/Segment action.
    // It is the same immutable owner, not another decoded DTO tag copy.
    std::map<std::uint64_t,std::shared_ptr<const ScriptTag>> actions;
};
// Typed values preserve the existing lazy-zero clock and same-tick sequence
// semantics. Capture rejects a staged reservation; source remains unchanged.
PortableLayerTimelineState export_portable_layer_timeline_state(const LayerTimeline& timeline,
    const PortableSceneCaptureBindings& captured, PortableLayerTimelineLimits limits = {},
    PortableLayerTimelineCaptureBindings* captured_activity = nullptr);
// Returns the existing same-owner/same-thread exclusive timeline reservation.
// Import writes no endpoint: archived Scene values provide the capture frame.
// The caller restores its logical frame clock before the next stage_advance.
LayerTimelineUpdate prepare_portable_layer_timeline_import(LayerTimeline& target,
    const PortableLayerTimelineState& state, const PortableSceneBindings& bindings,
    PortableLayerTimelineLimits limits = {}, PortableLayerTimelineImportBindings* imported_activity = nullptr);
std::size_t portable_layer_timeline_payload_bytes(const PortableLayerTimelineState& state,
    PortableLayerTimelineLimits limits = {});
std::string encode_portable_layer_timeline_state(const PortableLayerTimelineState& state,
    PortableLayerTimelineLimits limits = {});
PortableLayerTimelineState decode_portable_layer_timeline_state(std::string_view payload,
    PortableLayerTimelineLimits limits = {});

} // namespace selenis
