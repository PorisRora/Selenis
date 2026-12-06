// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "image_loader.hpp"
#include "scene.hpp"
#include "layer_transform.hpp"
#include "layer_shaders.hpp"
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace selenis {

// Returns owned PNG bytes, nullopt for a missing resource; IO failures throw.
using PngReader = std::function<std::optional<std::string>(std::string_view)>;
using LayerMaskReader = std::function<OrdinaryMaskLoadResult(std::string_view)>;

enum class LayerIntermediateCase { absent, disable, raw1, raw2, retained_format_enable };
struct LayerIntermediateMode {
    SceneIntermediateRender state;
    LayerIntermediateCase action = LayerIntermediateCase::absent;
};
// Pure owned metadata parsing; this does not allocate a target or accept a
// consumer. Exact 0 retains format/mask, exact 2 selects raw1, exact 1 raw2,
// other present strings enable with retained format. Embedded NUL rejects.
LayerIntermediateMode parse_layer_intermediate_mode(
    SceneIntermediateRender retained, std::optional<std::string_view> mode);

// Missing ordinary targets are diagnosed by the caller's existing log owner.
// The component neither creates a target nor owns a diagnostic callback.
enum class LayerPropertyOutcome { updated, missing_target };

// Explicit CLayerSet-style writes; ordinary lyprop still writes its next clone.
// Scalars use held factor units, not tag percentages. Absent values retain each
// bank's independent state. Texture/constant lists replace, including empty.
struct LayerDirectPropertyUpdate {
    std::optional<float> left,top,alpha,anchor_x,anchor_y,scale_x,scale_y,rotate;
    std::optional<bool> reverse_x,reverse_y,visible,negative,grayscale;
    std::optional<FloatRect> clip;
    std::optional<LayerBlendMode> mode;
    std::optional<std::uint32_t> color_key;
    std::optional<std::uint32_t> color_multiply; // Bounded packed 0xRRGGBB.
    std::optional<std::pair<int,int>> mask_transition; // vague, step
    std::optional<std::string> shader;
    std::optional<std::vector<LayerShaderConstant>> shader_constants;
    std::optional<std::vector<LayerShaderTexture>> shader_textures;
};
struct LayerDirectPropertyCandidate {
    SceneNode node;
    LayerTransformState transform;
    LayerShaderBinding shader;
};
LayerDirectPropertyCandidate prepare_layer_direct_properties(SceneNode node,
    LayerTransformState transform,LayerShaderBinding shader,
    const LayerDirectPropertyUpdate& update,const LayerShaderRegistry& shaders);
// Compose/validate before assigning matrix and logical gate to this candidate.
void assign_layer_transform(SceneNode& node,const LayerTransformState& transform);
void assign_layer_clip(SceneNode& node,FloatRect request,bool numeric_hierarchy=true);
struct LayerLogicalGeometry { float left=0,top=0,right=0,bottom=0,width=0,height=0; };
LayerLogicalGeometry layer_logical_geometry(const SceneNode& node,const LayerTransformState& transform) noexcept;

// Serial Scene owner API. Scene and callback dependencies must outlive this object.
// Defaults to canonical decimal root leaves. Explicit numeric_hierarchy accepts
// the LayerPath subset and group/nested property consumers. Only lyprop lives
// here; Runtime's separate layer-tree transaction owns lyc/lydel.
// Numeric-hierarchy groups accept exact intermediate_render 0/1/2, ordinary
// raw1/raw2 and valid gray masks. Extent priority is mask, positive local clip,
// then the evidenced ordinary child envelope. Offscreen pixels stay local and
// the final composite carries the incoming affine. Other-present enables,
// special-content automatic extents and unsupported frame-clip mappings reject.
// Image-leaf clip remains an independent source crop:
// signed integral origins and positive extents, bounded to one million, intersect
// the actual PNG. Disjoint requests produce explicit zero source/bounds while
// retaining image ownership; zero/negative input extents remain unsupported.
// Ordinary layermode names normal/add/multiply/screen retain a value-owned
// render style. New blend modes require an opaque destination at the real pass
// admission; transparent/intermediate alpha remains explicitly unsupported.
// Color-key and mask-transition typed renderer state does not invent tag fields.
class LayerCommands {
public:
    explicit LayerCommands(Scene& scene, PngReader reader = {}, ImageLimits limits = {},
                           bool numeric_hierarchy = false, LayerMaskReader mask_reader = {});
    LayerCommands(const LayerCommands&) = delete;
    LayerCommands& operator=(const LayerCommands&) = delete;
    LayerCommands(LayerCommands&&) = delete;
    LayerCommands& operator=(LayerCommands&&) = delete;

    void bind(std::string name, SceneNodeId id);
    // Project creation entry; decodes a real PNG, never substitutes an empty layer.
    void create_image(std::string name, SceneNodeId id, std::string_view file);
    void unbind(std::string_view name);
    std::optional<SceneNodeId> lookup(std::string_view name) const;
    std::size_t size() const noexcept { return bindings_.size(); }
    bool handles(std::string_view command) const noexcept;
    // Existing-target-only preparation, without publication; missing targets
    // throw so existing callers cannot accidentally publish a default node.
    SceneNode prepare(const ScriptTag& tag) const;
    // Own candidate or empty for an ordinary absent/deleted target. Validate
    // the bounded tag envelope and supported id syntax before lookup; a miss
    // does not inspect property fields, read resources or mutate Scene/bindings.
    // Reserved !/~ and malformed ids retain their unsupported status.
    std::optional<SceneNode> prepare_if_present(const ScriptTag& tag) const;
    LayerPropertyOutcome apply(const ScriptTag& tag);

private:
    SceneNode ordinary_leaf(SceneNodeId id) const;
    void require_free_binding(std::string_view name, SceneNodeId id) const;
    Scene& scene_;
    PngReader reader_;
    LayerMaskReader mask_reader_;
    ImageLimits image_limits_;
    std::map<std::string, SceneNodeId, std::less<>> bindings_;
    bool mutating_ = false;
    bool numeric_hierarchy_ = false;
};
} // namespace selenis
