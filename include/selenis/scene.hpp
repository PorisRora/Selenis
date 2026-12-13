// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "render_types.hpp"
#include "owned_metadata_version.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
class SurfaceCache;
class SurfaceLayerUse;
class LayerMatrixCache;
// An explicitly supplied real offscreen consumer. The CPU implementation stays
// the default; returned bytes are literal raw1/raw2 sampled channels.
class SceneIntermediateRenderer {
public:
    virtual ~SceneIntermediateRenderer() = default;
    virtual void validate_intermediate(const DrawList&, unsigned raw_format, RenderLimits) const = 0;
    virtual RgbaImage render_intermediate(const DrawList&, unsigned raw_format, RenderLimits) = 0;
    // Opt in only for deterministic ordinary passes whose rendered pixels do
    // not depend on the per-property CPU raster memo. Validation still runs.
    virtual bool allows_exact_preflight_reuse() const noexcept { return false; }
    // Opt in separately for immutable, unmasked shader passes. Complete raw
    // descriptor/device validation still precedes a read-only cache hit.
    virtual bool allows_exact_shader_preflight_reuse() const noexcept { return false; }
};
using SceneNodeId = std::uint64_t;
// Zero is the virtual root, never an actual node.
inline constexpr SceneNodeId scene_root = 0;
enum class SceneNodeKind { group, solid, image, emote_pending };

// Identity is separate from ordering: a mixed name always retains its full key.
enum class SiblingKeyKind : std::uint8_t { empty, numeric, identifier };
inline bool sibling_identifier(std::string_view name) noexcept {
    bool has_letter = false;
    for (const char c : name) {
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        if (!letter && (c < '0' || c > '9')) return false;
        has_letter = has_letter || letter;
    }
    return has_letter;
}
struct SiblingOrderKey {
    unsigned group;
    std::int32_t number;
    std::string_view name;
};
inline SiblingOrderKey sibling_order_key(SiblingKeyKind kind, std::int32_t number,
                                         std::string_view name) noexcept {
    if (kind == SiblingKeyKind::empty) return {0, 0, {}};
    if (kind == SiblingKeyKind::numeric) return {1, number, {}};
    auto digits = name;
    const bool negative = !digits.empty() && digits.front() == '-';
    if (negative) digits.remove_prefix(1);
    if (digits.empty() || digits.front() < '0' || digits.front() > '9') return {2, 0, name};
    const std::uint32_t limit = negative ? UINT32_C(2147483648) : UINT32_C(2147483647);
    std::uint32_t magnitude = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') break;
        const auto digit = static_cast<std::uint32_t>(c - '0');
        if (magnitude > (limit - digit) / 10) return {2, 0, name};
        magnitude = magnitude * 10 + digit;
    }
    const auto signed_number = negative ? -static_cast<std::int64_t>(magnitude)
                                        : static_cast<std::int64_t>(magnitude);
    return {1, static_cast<std::int32_t>(signed_number), name};
}
// Project compatibility order, not native's non-transitive mixed comparison.
// A tuple gives std::sort a strict weak order without changing serialized z or
// conflating digit-prefixed identifiers with numeric aliases.
inline int compare_sibling_keys(SiblingKeyKind left_kind, std::int32_t left_number, std::string_view left_name,
                                SiblingKeyKind right_kind, std::int32_t right_number, std::string_view right_name) noexcept {
    const auto left = sibling_order_key(left_kind, left_number, left_name);
    const auto right = sibling_order_key(right_kind, right_number, right_name);
    if (left.group != right.group) return left.group < right.group ? -1 : 1;
    if (left.number != right.number) return left.number < right.number ? -1 : 1;
    return left.name.compare(right.name);
}
inline bool valid_sibling_key(SiblingKeyKind kind, std::int32_t number, std::string_view name) noexcept {
    switch (kind) {
    case SiblingKeyKind::empty: return name.empty() && number == 0;
    case SiblingKeyKind::numeric: return name.empty();
    case SiblingKeyKind::identifier: return !name.empty();
    }
    return false;
}

struct SceneProperties {
    Affine2D transform;
    Color tint;
    double opacity = 1;
    bool visible = true;
    std::int32_t z = 0;
    std::optional<PixelRect> clip; // Frame coordinates, not local coordinates.
    std::string sibling_name;
    SiblingKeyKind sibling_kind = SiblingKeyKind::numeric;
    // Held logical scale admission, independent of visible and typed affine
    // determinant. Generic Scene matrices keep their prior metadata contract.
    bool transform_active = true;
};
// Raw identity is preserved. Ordinary raw1 and raw2 use original software
// consumers with project RGBA8 precision. Absent/nonpositive typed extent
// selects the evidenced ordinary child-envelope producer for that Scene view.
// Ordinary gray masks are retained resources; special branches and
// official-device pixels remain unverified.
struct SceneIntermediateRender {
    bool enabled = false;
    unsigned raw_format = 2;
    std::optional<PixelRect> local_extent; // Positive explicit request; otherwise automatic. Not frame clip.
    std::shared_ptr<const OrdinaryMaskImage> mask;
    std::optional<FloatRect> local_rectangle; // Held float32 clip; allocation rounds up separately.
};
enum class SceneLogicalEnvelopeKind { text_current_page, anime_key0, video_selected_ilayer, ui_content };
struct SceneLogicalEnvelopeObject {
    std::uint32_t parent = UINT32_MAX; // Node root, or an earlier object index.
    Affine2D transform;
    double width = 0, height = 0;
    bool contributes_rectangle = true; // Transform-only Line/Character containers use false.
};
// Pure selected-owner geometry. Drawing quads, outgoing text and wait icons do
// not substitute for logical bounds. A nonnull empty descriptor is known empty.
struct SceneLogicalEnvelope {
    SceneLogicalEnvelopeKind kind = SceneLogicalEnvelopeKind::text_current_page;
    std::vector<SceneLogicalEnvelopeObject> objects;
};
struct SceneIntermediateExtent {
    double x = 0, y = 0;
    unsigned width = 0, height = 0;
    bool automatic = false;
};
struct SceneIntermediateAllocationState; // Actual serial Group dimensions and completed output identity.

// An owning prepared output of the actual Scene allocation producer. The
// embedding records allocation -> actual render-owner/phase qualification at
// projection time. Neither Scene IDs, Source suppliers nor Group backlinks
// alone identify the SetSurface mutation receiver.
struct ScenePreparedSurfaceOutput {
    std::shared_ptr<SceneIntermediateAllocationState> owner;
    std::shared_ptr<SurfaceSourceOwner> previous, source;
    bool rasterized = false; // Actual producer result; a cache hit never requests a new GPU receiver.
};
// Trusted serial joint publication, with no Lua/provider/reentry. prepare is
// fallible and must only prepare owner/event updates and retirement storage.
// admit credits exact row storage before allocation; prepare additionally
// credits old/candidate tokens before returning. Output pointers are call-only.
// The caller retains previous outputs in real tokens until its existing safe
// point, including outputs not yet mirrored into a Group warm alias.
class SceneSurfaceOutputPublication {
public:
    virtual ~SceneSurfaceOutputPublication() = default;
    virtual void admit(std::size_t count, std::size_t row_metadata_bytes) = 0;
    virtual void prepare(const ScenePreparedSurfaceOutput* outputs, std::size_t count) = 0;
    virtual bool can_commit() const noexcept = 0;
    virtual void publish() noexcept = 0;
};
enum class SceneRenderStateCopy { independent, shared, reset, isolated_targets };
struct SceneNode {
    SceneNodeKind kind = SceneNodeKind::group;
    SceneProperties properties;
    FloatRect bounds{0, 0, 0, 0}; // Group nodes must leave this empty.
    std::shared_ptr<const RgbaImage> image;
    std::optional<PixelRect> source;
    Sampling sampling = Sampling::nearest; // Per node, not inherited from groups.
    SceneIntermediateRender intermediate;
    std::shared_ptr<const LayerShaderDrawBinding> shader;
    // Image-only original crop request; source remains its safe image
    // intersection (canonical {0,0,0,0} when empty). Never sent to a sampler.
    std::optional<PixelRect> requested_source;
    std::shared_ptr<const OrdinaryMaskImage> ordinary_mask;
    std::shared_ptr<OrdinaryMaskTransitionOwner> ordinary_mask_transition;
    unsigned surface_format = 2;
    std::shared_ptr<const SceneLogicalEnvelope> logical_envelope;
    std::shared_ptr<SceneIntermediateAllocationState> intermediate_allocation;
    LayerRenderStyle style;
    std::optional<FloatRect> source_rectangle; // Safe fractional image intersection.
    std::optional<FloatRect> requested_source_rectangle; // Held original float32 request.
    // Live source identity. Its image is sampled only for actual drawing;
    // metadata publication can precede an editing token's completion.
    std::shared_ptr<SurfaceSourceOwner> source_owner;
    std::shared_ptr<OrdinaryLayerCacheOwner> ordinary_cache;
    std::shared_ptr<LayerMatrixCache> matrix_cache;
    // Ordinary file layer ownership. A published DrawList only retains pixels.
    std::shared_ptr<const SurfaceLayerUse> surface_layer_use;
    // Logical queries/envelopes retain the original clip. Drawing keeps
    // bounds/source as the safe image intersection. Neither query mutates.
    std::optional<PixelRect> logical_clip() const noexcept;
    std::optional<FloatRect> logical_clip_rectangle() const noexcept;
    FloatRect logical_bounds() const noexcept;
    // A cold bookkeeping cell is not a retained allocation/output. Pure query.
    bool has_intermediate_allocation_state() const noexcept;
    // Held scalar endpoints, independently of the draw transform/bounding polygon.
    float logical_right(float held_left) const noexcept;
    float logical_bottom(float held_top) const noexcept;
};
// Reuses the actual node ingress checks. Graph topology, aggregate resource
// budgets and owner publication still belong to the receiving Scene candidate.
void validate_scene_node(const SceneNode& node);
// Original logical drawable geometry, before any intermediate raster folding.
// Includes hidden drawable nodes for leave tracking; no pixel-alpha hit promise.
struct SceneDrawableGeometry {
    SceneNodeId id = scene_root;
    bool visible = true;
    DrawQuad quad;
};
struct SceneLimits {
    std::size_t max_nodes = 4096;
    std::size_t max_depth = 64; // Actual root nodes have depth one.
    RenderLimits render;
    std::size_t max_intermediate_groups = 64; // Includes hidden enabled groups.
    // All enabled targets plus the eventual final frame; input/derived textures
    // also share the existing render texture count/capacity budget.
    std::size_t max_intermediate_bytes = 256 * 1024 * 1024;
    std::size_t max_envelope_objects = 16384;
    std::size_t max_envelope_bytes = 2 * 1024 * 1024;
};

struct SceneCheckpointNode {
    SceneNodeId id = scene_root;
    SceneNode node;
    SceneNodeId parent = scene_root;
    std::uint64_t sequence = 0;
};
// Original project owning in-process state, not a native serializer or memory API.
struct SceneCheckpoint {
    static constexpr std::string_view contract_id = "selenis.scene-checkpoint/v1";
    static constexpr std::uint32_t current_version = 1;
    std::uint32_t version = current_version;
    std::vector<SceneCheckpointNode> nodes;
    std::uint64_t next_sequence = 1;
    std::size_t payload_bytes = 0;
    bool valid() const noexcept { return bool(owner_); } // Captured, not prevalidated.
private:
    friend class Scene;
    std::shared_ptr<const unsigned char> owner_;
};

// Typed in-process update: existing identity only; topology/order stay owned
// by the receiving Scene. This is not an official ABI or checkpoint ingress.
struct SceneNodeUpdate {
    SceneNodeId id = scene_root;
    SceneNode node;
};
struct SceneNewNode {
    SceneNodeId id = scene_root;
    SceneNode node;
    SceneNodeId parent = scene_root;
};
// Original composition input: immutable local quads inserted at a node before
// its children. The node's visibility, transform, tint and frame clip apply.
// No callbacks or borrowed mutable owners run during graph traversal.
using SceneContent = std::map<SceneNodeId, std::vector<DrawQuad>>;
class Scene;
// An owning subtree enters the same traversal and render target at a content
// boundary. It is never flattened before its incoming context is applied.
// command_index inserts before that local content command (size means end);
// equal indices retain vector order. A virtual-root entry uses final overlay
// indices instead, after ordinary graph roots. Clip is parent-local and its
// mapping must stay inside the supported axis-aligned clip domain.
struct SceneAttachment {
    std::size_t command_index = 0;
    std::shared_ptr<const Scene> scene;
    SceneNodeId subtree_root = scene_root;
    std::shared_ptr<const SceneContent> content;
    Affine2D transform;
    Color tint;
    std::optional<PixelRect> clip;
};
using SceneAttachments = std::map<SceneNodeId, std::vector<SceneAttachment>>;
// Explicit optional retention, additional to each Scene's active render budget.
// Pixel capacity includes immutable outputs and input keys, deduplicated by image
// identity. Peak admission includes both previous and candidate cache owners.
struct SceneRasterCacheLimits {
    std::size_t max_entries = 64;
    std::size_t max_pixel_bytes = 256 * 1024 * 1024;
    std::size_t max_metadata_bytes = 2 * 1024 * 1024;
};
struct SceneRasterCacheStats {
    std::uint64_t hits = 0, misses = 0, rasterized_passes = 0, retention_skips = 0;
    std::size_t entries = 0, pixel_bytes = 0, metadata_bytes = 0;
};
// Serial caller-owned cache; it can span temporary copies of a logical Scene.
// Every flatten still validates full live metadata and active resource budgets.
// Successful frames publish a complete cache or clear optional retention when
// it cannot fit. A failed frame leaves cache resources/statistics unchanged.
class SceneRasterCache final {
public:
    explicit SceneRasterCache(SceneRasterCacheLimits limits = {});
    ~SceneRasterCache();
    SceneRasterCache(const SceneRasterCache&) = delete;
    SceneRasterCache& operator=(const SceneRasterCache&) = delete;
    SceneRasterCache(SceneRasterCache&&) = delete;
    SceneRasterCache& operator=(SceneRasterCache&&) = delete;
    void clear() noexcept; // Drops retention, preserving cumulative counters.
    SceneRasterCacheStats stats() const; // Pure current owning capacity, with fallible deduplication.
private:
    friend class Scene;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// Prevalidated owning graph replacement; publication performs no allocation.
class SceneEdit final {
public:
    SceneEdit();
    ~SceneEdit();
    SceneEdit(SceneEdit&&) noexcept;
    SceneEdit& operator=(SceneEdit&&) noexcept;
    SceneEdit(const SceneEdit&) = delete;
    SceneEdit& operator=(const SceneEdit&) = delete;
private:
    friend class Scene;
    struct Data;
    std::unique_ptr<Data> data_;
};

// A prepared transfer of exclusive, completed output cells between Scene banks.
class SceneOutputOwnerEdit final {
public:
    SceneOutputOwnerEdit();
    ~SceneOutputOwnerEdit();
    SceneOutputOwnerEdit(SceneOutputOwnerEdit&&) noexcept;
    SceneOutputOwnerEdit& operator=(SceneOutputOwnerEdit&&) noexcept;
private:
    friend class Scene;
    struct Data;
    std::unique_ptr<Data> data_;
};

class SceneRollback final {
public:
    SceneRollback();
    ~SceneRollback();
    SceneRollback(SceneRollback&&) noexcept;
    SceneRollback& operator=(SceneRollback&&) noexcept;
    std::size_t metadata_bytes() const;
private:
    friend class Scene;
    struct Data;
    std::unique_ptr<Data> data_;
};

// Serial owner API. Immutable image objects must not be mutated through aliases.
// Fallible mutations validate a staged graph and leave live content unchanged on error.
class Scene {
public:
    static constexpr std::size_t maximum_checkpoint_nodes = 4096;
    static constexpr std::size_t maximum_checkpoint_bytes = 576 * 1024 * 1024;
    explicit Scene(SceneLimits limits = {});
    ~Scene();
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;
    Scene(Scene&&) = delete;
    Scene& operator=(Scene&&) = delete;

    // Original project graph preparation API, not an official-core ABI.
    // Copies all IDs, parents, creation order and node values into independent
    // containers, sharing immutable images. Validates against this Scene's limits;
    // preserves its owner/checkpoint identity and keeps the greater creation-sequence
    // high-water mark of the two graphs. The source stays unchanged.
    // Errors leave this Scene and its edits unchanged. Success (including self-copy)
    // invalidates prior edits through a new revision.
    // Independent stages retain dimensions in a new owner; shared is for a
    // render snapshot of the same bank, reset starts a genuinely new bank.
    // isolated_targets is a same-bank command candidate: allocation/reset state
    // is independent, while actual property matrix/cache/mask owners retain
    // their identity. Preparing it never executes or renders those owners.
private:
    friend class Runtime;
    // Internal serial operation. Source is the bank replaced at publication.
    // Runtime identifies groups which this command cannot render or reconfigure.
    // Retired subtrees and fresh nodes are applied to one final graph.
    void prepare_bank_replacement(const Scene& source,const std::function<bool(SceneNodeId)>& unchanged,
                                  std::vector<SceneNewNode> create = {},
                                  const std::vector<SceneNodeId>& remove_roots = {});
public:
    void copy_from(const Scene& source, SceneRenderStateCopy render_state = SceneRenderStateCopy::independent);
    // Exchanges the entire Impl: limits, graph, owner and revision. No allocation;
    // checkpoints and prepared edits follow content, while Scene references stay
    // stable. Self-swap is harmless. Dual-view callers use matching limits.
    void swap(Scene& other) noexcept;
    // Only the unpublished replacement may detach descriptors during staging.
    // The old bank and its completed surfaces remain live until commit.
    SceneOutputOwnerEdit stage_preserve_output_owners(const Scene& retiring);
    bool can_commit_output_owners(const Scene& retiring, const SceneOutputOwnerEdit&) const noexcept;
    bool commit_preserve_output_owners(Scene& retiring, SceneOutputOwnerEdit&&) noexcept;
    SceneRollback stage_rollback() const;
    void rollback(SceneRollback&& state) noexcept;
    // Owned node/topology values only. Retained resource contents and executed
    // cache/allocation state are independent; this grants no admission.
    OwnedMetadataVersion owned_node_version() const noexcept;
    // Declared owned graph/container capacities only; shared pixel/shader/text
    // owners retain their original ledgers. No checkpoint/snapshot allocation.
    std::size_t declared_graph_storage_bytes() const;
    // Exact already completed allocation/output record, without rendering or
    // sampling pixels. Runtime supplies its creation-owner provenance separately.
    std::optional<ScenePreparedSurfaceOutput> completed_surface_output(SceneNodeId id) const;

    void create(SceneNodeId id, SceneNode node, SceneNodeId parent = scene_root);
    // Publish a new actual E-mote source and its matching empty raster-cache cell.
    void publish_emote_frame(SceneNodeId id, SceneNode frame);
    void update(SceneNodeId id, SceneNode node); // Keeps hierarchy and creation order.
    // Atomic internal value projection with the same node-normalization rules
    // as update. Count AND input capacity must fit max_nodes. Missing/duplicate
    // IDs are errors. All nodes stage in one graph; complete graph/resource
    // validation runs once on the final candidate, not intermediate prefixes.
    // Its SceneEdit uses the normal owner/revision/allocation-version guards.
    SceneEdit stage_updates(const std::vector<SceneNodeUpdate>& updates) const;
    // Surface replacement clears the leaf mask even for the same image.
    void assign_surface(SceneNodeId id, SceneNode node);
    // Groups retain a mask independently of intermediate enablement. A leaf
    // accepts only format 1/2 with matching logical dimensions; invalid input
    // retains its old mask and returns false. A null mask explicitly clears.
    bool set_ordinary_mask(SceneNodeId id, std::shared_ptr<const OrdinaryMaskImage> mask);
    void set_properties(SceneNodeId id, SceneProperties properties);
    void set_intermediate_render(SceneNodeId id, SceneIntermediateRender state);
    void reparent(SceneNodeId id, SceneNodeId parent = scene_root);
    void remove(SceneNodeId id); // Removes the whole subtree; unknown IDs are errors.
    void clear() noexcept; // Does not reset sibling creation order.
    SceneEdit stage_edit(const std::vector<SceneNodeId>& remove_roots,
                         std::vector<SceneNewNode> create) const;
    // Consumes a private, unpublished tree. Failure leaves it empty and
    // invalidates its old edit tokens. Admission precedes any target reset.
    void edit_unpublished_tree(const std::vector<SceneNodeId>& remove_roots,
                               std::vector<SceneNewNode> create) &&;
    // Cross-Scene value transfer with preserved IDs and creation order, using
    // the receiver's normal validation and edit authority. This is not a
    // checkpoint from another owner. Resource/alias lifetimes belong to callers.
    SceneEdit stage_preserved_edit(const std::vector<SceneNodeId>& remove_roots,
                                  const std::vector<SceneCheckpointNode>& insert,
                                  std::uint64_t source_next_sequence) const;
    // Reserve a synchronous ordinary NEXT path edit. Keep the full graph
    // preparation for non-leaf removals and active intermediate ancestors.
    std::optional<SceneEdit> stage_local_structure(const std::vector<SceneNodeId>& remove_roots,
        const std::vector<SceneNewNode>& create) const;
    bool can_commit_edit(const SceneEdit& edit) const noexcept;
    bool commit_edit(SceneEdit&& edit) noexcept;

    bool contains(SceneNodeId id) const noexcept;
    std::size_t size() const noexcept;
    // Pure current graph/resource admission. No rendering, publication or
    // mutation revision change; retained mutable resource aliases are rechecked.
    void validate_retained_metadata() const;
    // Compare only owned fields copied by an unforked bank refresh.
    // Resource admission and event/interaction publication remain independent.
    bool matches_current_descriptor(SceneNodeId id, const Scene& current) const;
    // Serial call-only borrowing for joint retained-resource admission. Visits
    // actual stored nodes in ascending logical ID order, without snapshots,
    // rendering or resource callbacks. This is independent of draw order.
    // The trusted visitor must not mutate this Scene or retain these references.
    void visit_owned_nodes(const std::function<void(SceneNodeId, const SceneNode&)>& visit) const;
    // Serial call-only borrow. Do not mutate the node, retain this reference
    // across Scene edits/swaps, or invoke foreign editors while using it.
    const SceneNode& node_readonly(SceneNodeId id) const;
    SceneNode node(SceneNodeId id) const; // Independent value snapshot.
    SceneNodeId parent(SceneNodeId id) const;
    std::vector<SceneNodeId> children(SceneNodeId id = scene_root) const;
    // Back-to-front logical solid/image order with inherited world properties.
    // Validates the full graph but performs no offscreen rasterization or IO.
    std::vector<SceneDrawableGeometry> drawable_geometry() const;
    // Same pure request resolver used by validation and pass planning. May
    // report a confirmed zero request; it does not allocate or render a target.
    // Content keys identify external producers; absent logical descriptors stay
    // unknown when automatic extent actually consumes those sources.
    SceneIntermediateExtent query_intermediate_extent(SceneNodeId id,
                                                     const SceneContent& content = {}) const;
    // A successful const flatten may publish small allocation dimensions for
    // this bank. Pixel retention is optional and separate; failed frames leave
    // allocation metadata and raster cache publication unchanged.
    DrawList flatten(unsigned width, unsigned height, Color clear = {0, 0, 0, 0}) const;
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content) const;
    // Final frame-coordinate quads share all pass, texture and command budgets.
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                     const std::vector<DrawQuad>& overlay) const;
    DrawList flatten(unsigned width, unsigned height, Color clear, SceneRasterCache& cache) const;
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                     const std::vector<DrawQuad>& overlay, SceneRasterCache& cache) const;
    // All snapshots, passes, masks, content and overlays share receiver limits.
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                     const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments) const;
    // Uncached candidate rendering with the same explicit backend as Display.
    // Does not publish live Surface outputs or populate a final-frame cache.
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                     const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments,
                     std::shared_ptr<SceneIntermediateRenderer> renderer) const;
    // Validate the entire candidate, optionally borrowing a completed Display
    // intermediate. Never publish allocation dimensions, Sources or cache
    // counters. Missing/unsupported keys run the actual intermediate backend.
    // Admit a committed graph for transient preflight. A graph which needs
    // owner preparation or allocation resets still needs an independent copy.
    bool admit_borrowed_preflight() const;
    void preflight(unsigned width, unsigned height, Color clear, const SceneContent& content,
                   const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments,
                   const SceneRasterCache* last_display,
                   std::shared_ptr<SceneIntermediateRenderer> renderer,
                   bool isolate_borrowed_owners = false) const;
    DrawList flatten(unsigned width, unsigned height, Color clear, const SceneContent& content,
                     const std::vector<DrawQuad>& overlay, const SceneAttachments& attachments,
                     SceneRasterCache& cache) const;

    // Actual mutable offscreen output producer. All output sources enter the
    // supplied serial SurfaceCache ledger before Group publication. Optional
    // raster retention remains separate from this observable owning output.
    DrawList flatten_surface_outputs(unsigned width, unsigned height, Color clear,
        const SceneContent& content, const std::vector<DrawQuad>& overlay,
        const SceneAttachments& attachments, SurfaceCache& outputs,
        SceneRasterCache* cache = nullptr, SceneSurfaceOutputPublication* publication = nullptr,
        std::shared_ptr<SceneIntermediateRenderer> renderer = {}) const;
    // Pure alias to an already completed ordinary Group output. Never renders,
    // forks a property, reads resources, samples pixels or warms an empty owner.
    std::shared_ptr<SurfaceSourceOwner> intermediate_surface(SceneNodeId id) const;

    // Apply the existing capture budgets without copying render state.
    void validate_checkpoint_capture(std::size_t maximum_payload = maximum_checkpoint_bytes) const;
    SceneCheckpoint export_checkpoint(
        std::size_t maximum_payload = maximum_checkpoint_bytes) const;
    // Same Impl owner only (follows swap). Stages and validates all nodes/images;
    // preserves the current creation-sequence high-water mark. No rendering or IO.
    void restore_checkpoint(const SceneCheckpoint& checkpoint,
                            std::size_t maximum_payload = maximum_checkpoint_bytes);

private:
    friend class Runtime;
    // Snapshot IDs, never node pointers. Listeners can change both banks
    // during input delivery. A later lookup must observe the new live state.
    enum class SiblingOrder { ascending, descending };
    std::vector<SceneNodeId> preorder_ids(SiblingOrder order) const;
    // Changes one pending placement. Finish its property/event edit only after
    // all fallible geometry preparation. General Scene ingress stays separate.
    struct PendingVisualFields {
        bool crop = false, visibility = false, opacity = false;
    };
    bool try_pending_visual_edit(SceneNodeId id, SceneNode node, PendingVisualFields fields,
                                 const std::function<void()>& publish_owners);
    void update_node(SceneNodeId, SceneNode, bool emote_frame);
    friend class PortableSceneAccess;
    // Separately validated portable graph ingress; owning checkpoints retain
    // their original same-owner/version/high-water guards.
    SceneEdit stage_replacement(const std::vector<SceneCheckpointNode>& nodes,
                                std::uint64_t next_sequence) const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace selenis
