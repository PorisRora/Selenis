// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "layer_transform.hpp"
#include "scene.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
class LayerOwnedChild;
struct LayerChildExecutionContext;
struct LayerPropertyValue;
enum class AnimeMode { init, add, end };

struct AnimeFrame {
    std::string file;
    std::optional<PixelRect> source; // Requested signed integer clip, before image intersection.
    LayerTransformState transform;
    bool center_anchor_x = true, center_anchor_y = true;
    double opacity = 1;
    bool visible = true;
    Color tint;
    // Real mutable display-frame owner. Metadata-only legacy inputs keep this
    // empty; an actual A4 producer resolves its complete layer before Init/Add.
    std::shared_ptr<LayerOwnedChild> owner;
};

struct AnimeRequest {
    AnimeMode mode = AnimeMode::init;
    std::string layer;
    std::shared_ptr<const AnimeFrame> frame; // Null only for end.
    std::uint32_t time_ms = 0; // Absolute sequence key, not frame duration.
    std::int32_t repeat = -1; // Additional cycles; -1 indefinitely.
};

// Exact init/add/end subset. Init/add accept an explicit layermode=normal,
// selecting the same ordinary image SceneNode as the omitted mode. IO, alias
// expansion and layer lookup are external.
// Missing loop is -1; absent add/end time is zero (native Add ignores zero).
// Unsupported native mask, shader, blend, debug-skip and wait branches reject.
AnimeRequest prepare_anime_request(const ScriptTag& tag);

// Control envelope for the actual retained-frame producer. Frame fields keep
// their original owning tag byte domain and are resolved by the common layer
// factory; this parser neither reads resources nor normalizes their names.
// Strict decimal int32 is a bounded subset of native atoi. Time uses its low
// uint32 word, and every negative repeat remains an indefinite repeat value.
struct LayerAnimationRequest {
    AnimeMode mode = AnimeMode::init;
    std::string layer;
    std::uint32_t time_ms = 0;
    std::optional<std::int32_t> repeat;
    std::optional<ScriptTag> frame_properties;
};
LayerAnimationRequest prepare_layer_animation_request(const ScriptTag& tag);

// Real image frame materialization. Crop is local source, never screen clip.
// Positive clip extents intersect the actual image; remaining pixels start at
// local (0,0). A disjoint clip has zero bounds/source, retaining the real image
// and frame visibility. Nonpositive clip extents disable cropping for drawing.
// Missing anchor axes use half the full image extent, before applying crop.
// This builds drawable geometry, not native GetWidth/GetHeight or hit geometry;
// the sample retains the requested source. Outer geometry is a separate owner.
SceneNode make_anime_frame_node(const AnimeFrame& frame,
                               std::shared_ptr<const RgbaImage> image);

struct AnimeSample {
    SceneNodeId target = scene_root;
    std::shared_ptr<const AnimeFrame> frame;
    std::uint32_t frame_time_ms = 0;
    std::uint64_t cycle = 0;
    bool completed = false; // Final end deadline reached; last real frame stays.
    // Native IsPlaying asks whether the next ordered entry is a real frame.
    // It can be false on the last frame before end, even in a repeating cycle.
    bool playing = false;
};

struct AnimeLimits {
    std::size_t max_animations = 128;
    std::size_t max_frames = 4096; // Includes terminal entries, across all IDs.
    std::size_t max_metadata_bytes = 4 * 1024 * 1024;
};

enum class LayerAnimationPhase { execute, display, update_query };
struct LayerAnimationValue {
    std::map<std::uint32_t, std::shared_ptr<const AnimeFrame>> frames;
    std::uint32_t start_ms=0, frame_time_ms=0, dirty=4;
    std::int32_t remaining_repeat=-1;
    std::uint64_t cycle=0;
    bool completed=false;
    std::optional<std::uint32_t> last_now;
};
// Projects only the retained frame subtree. The receiving Scene applies the
// actual outer animation property and incoming context in its normal traversal;
// this does not render an intermediate image or sample the source during query.
SceneAttachment layer_animation_frame_attachment(const LayerAnimationValue& selection,
    SceneLimits limits = {}, bool pending = false);
// ExecuteInner delegates to the actual selected display object after CalcFrame.
// The caller has already applied the outer Animation's incoming transform and
// visibility gate. Holding this selection keeps the selected child alive while
// its listener may replace the table, delete the wrapper or throw.
void execute_layer_animation_frame(const LayerAnimationValue& selection,
    const LayerChildExecutionContext& context);
// The actual Scene candidate may use an unpublished phase selection without
// changing the live timing cell. Sampling still happens at Scene flattening.
void project_layer_animation(const LayerPropertyValue& property,const LayerAnimationValue& selection,
    Scene& destination,SceneNodeId parent,SceneNodeId& next_id,bool pending=false);
class LayerAnimationState;
class LayerAnimationEdit final {
public:
    LayerAnimationEdit();
    ~LayerAnimationEdit();
    LayerAnimationEdit(LayerAnimationEdit&&) noexcept;
    LayerAnimationEdit& operator=(LayerAnimationEdit&&) noexcept;
    LayerAnimationEdit(const LayerAnimationEdit&)=delete;
    LayerAnimationEdit& operator=(const LayerAnimationEdit&)=delete;
    std::shared_ptr<const LayerAnimationValue> candidate() const noexcept;
    bool committed() const noexcept;
    void retire() noexcept;
private:
    friend class LayerAnimationState;
    struct Data;
    std::shared_ptr<Data> data_;
};
// An owning mutable table alias. Each selected Animation has its own table;
// entries retain the actual frame objects shared by true copies. No IO, clock
// sampling or Scene flattening occurs in table queries or membership edits.
class LayerAnimationFramesView final {
public:
    std::shared_ptr<const LayerAnimationValue> read() const noexcept;
    LayerAnimationEdit prepare_set(std::uint32_t key, std::shared_ptr<const AnimeFrame> frame) const;
    LayerAnimationEdit prepare_erase(std::uint32_t key) const;
    bool can_commit(const LayerAnimationEdit&) const noexcept;
    bool commit(LayerAnimationEdit&&) const noexcept;
private:
    friend class LayerAnimationState;
    explicit LayerAnimationFramesView(std::shared_ptr<LayerAnimationState> owner);
    std::shared_ptr<LayerAnimationState> owner_;
};
// Unique per selected property, independent of SceneNodeId. Runtime supplies
// its one sampled common Now to the real Execute/GetUpdate/Display paths.
// Snapshot/preparation retains frame objects without copying callback targets.
class LayerAnimationState final : public std::enable_shared_from_this<LayerAnimationState> {
public:
    explicit LayerAnimationState(AnimeLimits limits = {});
    ~LayerAnimationState();
    LayerAnimationState(const LayerAnimationState&)=delete;
    LayerAnimationState& operator=(const LayerAnimationState&)=delete;
    std::shared_ptr<LayerAnimationState> clone() const;
    std::shared_ptr<const LayerAnimationValue> read() const noexcept;
    std::uint64_t revision() const noexcept;
    std::size_t metadata_bytes() const;
    // Successful metadata growth invalidates retained-owner budget proofs.
    // Lease release and publication of already prepared values only reduce
    // or preserve the charged allocations.
    static std::uint64_t metadata_growth_revision() noexcept;
    // A saturated counter disables conservative budget admission.
    static std::uint64_t cumulative_metadata_growth() noexcept;
    LayerAnimationFramesView ref_frames();
    LayerAnimationEdit prepare_init(std::shared_ptr<const AnimeFrame> frame);
    LayerAnimationEdit prepare_add(std::uint32_t key, std::shared_ptr<const AnimeFrame> frame);
    LayerAnimationEdit prepare_repeat(std::int32_t repeat);
    LayerAnimationEdit prepare_phase(std::uint32_t now, LayerAnimationPhase phase);
    LayerAnimationEdit prepare_consumed(std::uint32_t bits);
    LayerAnimationEdit prepare_restore(LayerAnimationValue value);
    bool can_commit(const LayerAnimationEdit&) const noexcept;
    bool commit(LayerAnimationEdit&&) noexcept;
    LayerAnimationEdit stage_rollback() const;
    void rollback(LayerAnimationEdit&& state) noexcept;
    std::shared_ptr<const AnimeFrame> selected_frame() const;
    bool playing() const noexcept;
private:
    friend class LayerAnimationFramesView;
    friend class LayerAnimationEdit;
    struct Data;
    std::shared_ptr<Data> data_;
    LayerAnimationEdit prepare(LayerAnimationValue value);
    LayerAnimationValue copy_value() const;
};

// Original owning serial value component, like LayerTree. Main stages a copy,
// resolves/validates real resources and Scene edits, then swaps all owners.
// IDs never rebind by layer name. Current/next versions may share an ID; keep
// old current IDs until actual retirement. No IO, Lua or implicit script wait.
class AnimeCommands final {
public:
    explicit AnimeCommands(AnimeLimits limits = {});
    AnimeCommands(const AnimeCommands&) = default;
    AnimeCommands& operator=(const AnimeCommands& other);
    AnimeCommands(AnimeCommands&&) noexcept = default;
    AnimeCommands& operator=(AnimeCommands&&) noexcept = default;

    // init replaces this ID's sequence and resets timing. Main supplies a fresh
    // ID when replacing an actual layer. add/end require an initialized ID.
    // Duplicate time replaces; end may overwrite the final real frame. A sole
    // end must be terminal. Add may reopen it by replacing that exact key.
    void apply(SceneNodeId target, const AnimeRequest& request);
    std::optional<AnimeSample> sample(SceneNodeId target) const;
    // The reference dimension getters query frame key zero, independently of
    // the current displayed key. Returned metadata owns its immutable frame.
    std::shared_ptr<const AnimeFrame> initial_frame(SceneNodeId target) const noexcept;
    // uint32 milliseconds, monotonic while objects live; wrap is unsupported.
    // First advance anchors each sequence; zero retains native start sentinel.
    // Returns every owned sample so the caller can publish both layer versions.
    // Failed advance leaves all clocks and frame choices unchanged.
    std::vector<AnimeSample> advance(std::uint32_t now_ms);
    // Main selects the IDs actually evaluated at this phase, e.g. current IDs
    // after flip. Pending/hidden/paused IDs not selected keep their start/key.
    // This phase choice is caller policy, not verified native scheduling parity.
    // Only selected samples emit. Unknown, root or duplicate IDs reject.
    std::vector<AnimeSample> advance(std::uint32_t now_ms,
                                    const std::vector<SceneNodeId>& evaluated);
    void erase(SceneNodeId target) noexcept;
    void erase(const std::vector<SceneNodeId>& targets) noexcept;
    void clear() noexcept;
    void swap(AnimeCommands& other) noexcept;
    friend void swap(AnimeCommands& a, AnimeCommands& b) noexcept { a.swap(b); }

    std::size_t size() const noexcept { return tracks_.size(); }
    std::size_t frame_count() const noexcept;
    std::size_t metadata_bytes() const noexcept;
    std::optional<std::uint32_t> clock() const noexcept { return clock_; }
    bool contains(SceneNodeId target) const noexcept { return tracks_.count(target) != 0; }
    // Includes finished/one-frame objects: they still own visible frame state.
    // Existing script/playback checkpoints must reject while !empty().
    bool empty() const noexcept { return tracks_.empty(); }

private:
    struct Track {
        std::string layer;
        std::map<std::uint32_t, std::shared_ptr<const AnimeFrame>> frames;
        std::uint32_t start_ms = 0, frame_time_ms = 0;
        std::int32_t remaining_repeat = -1;
        std::uint64_t cycle = 0;
        bool completed = false;
    };
    void apply_in_place(SceneNodeId target, const AnimeRequest& request);
    void check_limits() const;
    AnimeLimits limits_;
    std::map<SceneNodeId, Track> tracks_;
    std::optional<std::uint32_t> clock_;
};
} // namespace selenis
