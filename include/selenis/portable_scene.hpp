// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_shaders.hpp"
#include "layer_matrix_cache.hpp"
#include "portable_images.hpp"
#include "scene.hpp"
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace selenis {
using PortableSceneNodeId = std::uint64_t;
using PortableSceneProgramId = std::uint64_t;
using PortableSceneMaskId = std::uint64_t;
struct PortableSceneMask {
    PortableSceneMaskId id = 0;
    unsigned width = 0, height = 0;
    std::string requested_resource, resolved_resource;
    std::vector<unsigned char> values;
};
struct PortableSceneIntermediate {
    bool enabled = false;
    unsigned raw_format = 2;
    std::optional<PixelRect> local_extent;
    PortableSceneMaskId mask = 0;
    std::optional<FloatRect> local_rectangle;
};
struct PortableSceneShaderProgram {
    PortableSceneProgramId id = 0;
    std::string shader_id, resource, fragment;
    LayerShaderLanguage language = LayerShaderLanguage::glsl_es;
};
struct PortableSceneShaderTexture {
    std::string name, resource;
    PortableImageId image = 0;
};
struct PortableSceneShaderBinding {
    PortableSceneProgramId program = 0;
    std::vector<LayerShaderConstant> constants;
    std::vector<PortableSceneShaderTexture> textures;
};
struct PortableSceneNode {
    PortableSceneNodeId id = 0, parent = 0;
    std::uint64_t sequence = 0;
    SceneNodeKind kind = SceneNodeKind::group;
    SceneProperties properties;
    FloatRect bounds{0, 0, 0, 0};
    PortableImageId image = 0;
    std::optional<PixelRect> source;
    Sampling sampling = Sampling::nearest;
    PortableSceneIntermediate intermediate;
    std::optional<PortableSceneShaderBinding> shader;
    std::optional<PixelRect> requested_source;
    PortableSceneMaskId ordinary_mask = 0;
    unsigned surface_format = 2;
    std::optional<SceneLogicalEnvelope> logical_envelope;
    LayerRenderStyle style;
    std::optional<FloatRect> source_rectangle, requested_source_rectangle;
    std::optional<LayerMatrixCacheState> matrix_cache;
};
// One complete value tree. The owning Runtime retains current and next trees
// separately and restores their LayerTree/message/input/animation domains too.
struct PortableSceneState {
    // v5 retains ordinary styles, raw opacity and exact fractional crops/extents.
    // Rectangles use binary64 because even a float32 request's safe
    // intersection is computed in doubles and must not be rounded again.
    // v6 also preserves the explicit transform gate, independently of matrix
    // values. Earlier layouts retain their bytes and default this gate to true.
    // v7 admits explicit UI content descriptors; their actual producer is
    // validated by the owning joint archive. Ordinary trees keep v6 bytes.
    // v8 preserves the last completed matrix independently of pending properties.
    // Default identity caches remain implicit in older layouts.
    // v9 retains an explicit empty sibling key.
    // v10 adds a pixel-free E-mote canvas with dimensions and ordinary source crops.
    static constexpr std::uint32_t current_version = 10;
    std::uint32_t version = 6;
    std::vector<PortableSceneNode> nodes;
    std::vector<PortableSceneShaderProgram> programs;
    std::uint64_t next_sequence = 1;
    std::vector<PortableSceneMask> masks;
};
struct PortableSceneLimits {
    static constexpr std::size_t maximum_payload_bytes = 64 * 1024 * 1024;
    std::size_t payload_bytes = maximum_payload_bytes;
    std::size_t max_nodes = Scene::maximum_checkpoint_nodes;
    std::size_t max_depth = 64;
    std::size_t max_programs = 256;
    std::size_t max_envelope_objects = 16384;
    std::size_t max_envelope_bytes = 2 * 1024 * 1024;
};
// Process-local source-ID mapping. The archive stores only freshly assigned
// archive IDs. Current/next may share this context if their live IDs represent
// one logical layer namespace; unrelated Scene owners use separate contexts.
struct PortableSceneCaptureBindings {
    std::map<SceneNodeId, PortableSceneNodeId> nodes;
    PortableSceneNodeId next_id = 1;
    std::map<std::shared_ptr<const OrdinaryMaskImage>, PortableSceneMaskId,
        std::owner_less<std::shared_ptr<const OrdinaryMaskImage>>> masks;
    PortableSceneMaskId next_mask_id = 1;
    void swap(PortableSceneCaptureBindings& other) noexcept;
};
using PortableSceneImageProvenance = std::function<PortableImageProvenance(
    const std::shared_ptr<const RgbaImage>&)>;
// Must rebuild a real published program with a new backend/context owner. The
// program's ID/resource/fragment/language must match the archived description;
// generation is assigned by that new owner and is never an archive handle.
using PortableSceneShaderResolver = std::function<std::shared_ptr<const LayerShaderProgram>(
    const PortableSceneShaderProgram&)>;
struct PortableSceneBindings {
    std::map<PortableSceneNodeId, SceneNodeId> nodes; // Complete injective mapping.
    PortableSceneShaderResolver shader;
    // Optional complete resolution table, shared by value across scene views.
    // With no bindings, this scene reconstructs its own immutable mask owners.
    std::map<PortableSceneMaskId, std::shared_ptr<const OrdinaryMaskImage>> masks;
};
// Source observation and both contexts retain their old state on any failure.
// This captures no SceneContent quads, LayerTree metadata, timeline or VM state.
PortableSceneState export_portable_scene_state(const Scene& scene,
    PortableImageCapture& images, PortableSceneCaptureBindings& captured,
    PortableSceneLimits limits = {}, PortableSceneImageProvenance provenance = {},
    const std::set<SceneNodeId>& ui_content_nodes = {});
// Resolves complete owners before staging. A stale/foreign SceneEdit cannot
// publish. Runtime coordinates can_commit_edit for every domain on the serial
// owner thread before its nonthrowing joint publication; no long-lived prepare
// may overwrite a changed target. Shader resolver callbacks must be isolated.
SceneEdit prepare_portable_scene_state(const Scene& target, const PortableSceneState& state,
    const PortableImageBindings& images, const PortableSceneBindings& bindings,
    PortableSceneLimits limits = {});
void restore_portable_scene_state(Scene& target, const PortableSceneState& state,
    const PortableImageBindings& images, const PortableSceneBindings& bindings,
    PortableSceneLimits limits = {});
std::size_t portable_scene_payload_bytes(const PortableSceneState& state,
    PortableSceneLimits limits = {});
std::string encode_portable_scene_state(const PortableSceneState& state,
    PortableSceneLimits limits = {});
PortableSceneState decode_portable_scene_state(std::string_view payload,
    PortableSceneLimits limits = {});
} // namespace selenis
