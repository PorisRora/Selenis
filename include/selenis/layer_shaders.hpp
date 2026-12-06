// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "images.hpp"
#include "resources.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace selenis {

// Android Rev3294 static ABI. Vertex implementation belongs to the backend;
// no native or game shader sources are included here.
struct LayerShaderAbi {
    static constexpr std::string_view position = "position"; // vec4, clip space
    static constexpr std::string_view back_coord = "coord0"; // vec2
    static constexpr std::string_view fore_coord = "coord1"; // vec2
    static constexpr std::string_view back_varying = "resultCoord0"; // vec2
    static constexpr std::string_view fore_varying = "resultCoord1"; // vec2
    static constexpr std::string_view back_sampler = "textureBack";
    static constexpr std::string_view fore_sampler = "textureFore";
    static constexpr std::string_view mask_sampler = "textureMask";
    static constexpr std::string_view alpha = "alpha"; // float
    static constexpr std::string_view color_multiply = "colorMultiply"; // vec3
    static constexpr std::string_view mask_vague = "maskTransitionVague"; // float
    static constexpr std::string_view mask_step = "maskTransitionStep"; // float
    static constexpr unsigned back_unit = 0, fore_unit = 1, mask_unit = 2;
    static constexpr unsigned first_user_unit = 3;
};

struct LayerShaderLimits {
    std::size_t max_programs = 256;
    std::size_t max_source_bytes = 256 * 1024;
    std::size_t max_total_source_bytes = 8 * 1024 * 1024;
    std::size_t max_name_bytes = 1024;
    std::size_t max_constants = 64;
    std::size_t max_values_per_constant = 256;
    std::size_t max_total_constant_values = 1024;
    std::size_t max_textures = 8;
    std::size_t max_texture_rgba_bytes = 64 * 1024 * 1024;
};

enum class LayerShaderLanguage { glsl_es, hlsl };

// Exact resource classification; compiled binaries/effects extensions reject.
LayerShaderLanguage layer_shader_language(std::string_view resource);

struct LayerShaderSource {
    std::string id; // program registry key, never a SceneNodeId
    std::string resource;
    std::string fragment;
    std::uint64_t generation = 0;
    LayerShaderLanguage language = LayerShaderLanguage::glsl_es;
};

// Backend owns the compiled, linked executable and its context lifetime policy.
class LayerShaderBackendProgram {
public:
    virtual ~LayerShaderBackendProgram() = default;
    virtual LayerShaderLanguage source_language() const noexcept { return LayerShaderLanguage::glsl_es; }
};
using LayerShaderCompiler = std::function<std::shared_ptr<const LayerShaderBackendProgram>(
    const LayerShaderSource&)>;
// Expand a current magic path to a mounted key; no suffix or OS path fallback.
using LayerShaderPathResolver = std::function<std::string(std::string_view)>;
using LayerShaderTextureReader = std::function<std::shared_ptr<const RgbaImage>(std::string_view)>;

struct LayerShaderProgram {
    LayerShaderSource source;
    std::shared_ptr<const LayerShaderBackendProgram> backend;
};
struct LayerShaderConstant {
    std::string name;
    // Flat scalar values. HLSL float4 arrays consume complete groups of four.
    std::vector<float> values;
};
struct LayerShaderTexture {
    std::string name;
    std::string resource;
    std::shared_ptr<const RgbaImage> image;
};
// Scene keeps this owned value in its current/next state. Absent property lists
// retain old values; a present empty list clears that list. Empty shader unbinds.
// Names may precede registration; constants/textures retain ordered duplicates.
struct LayerShaderBinding {
    std::string shader;
    std::vector<LayerShaderConstant> constants;
    std::vector<LayerShaderTexture> textures;
};
// Bounded pure descriptor validation, with the same shape/name/numeric rules
// used by LayerShaderRegistry. Does not resolve or compile a program.
void validate_layer_shader_binding_metadata(const LayerShaderBinding& binding,
    LayerShaderLimits limits = {});
struct LayerShaderPropertyUpdate {
    LayerShaderBinding binding;
    // Allows the ordinary-property consumer to admit named shader arguments.
    // A name also used by ordinary geometry still participates in both consumers.
    std::vector<std::string> consumed_fields;
};
// Snapshot a frame after resolving its program name. The retained executable,
// source and images outlive registry replacement and Scene mutation.
struct LayerShaderDrawBinding {
    std::shared_ptr<const LayerShaderProgram> program;
    std::vector<LayerShaderConstant> constants;
    std::vector<LayerShaderTexture> textures;
    // Registry-produced immutable descriptors retain their own control block.
    // A copy or a direct external binding cannot inherit this identity.
    std::weak_ptr<const LayerShaderDrawBinding> immutable_self{};
};

// Pure transport guard for bound descriptors, including direct C++ ingress.
// No registry/context access or GLSL reflection; absent shader uses no descriptor.
void validate_layer_shader_draw_binding(const LayerShaderDrawBinding& binding,
    LayerShaderLimits limits = {});

// Per-Runtime serial owner, independent of Runtime/Scene/GLES. Registration must
// compile/link before publication; a missing compiler is an explicit error.
class LayerShaderRegistry {
public:
    explicit LayerShaderRegistry(std::shared_ptr<const Resources> resources,
        LayerShaderCompiler compiler = {}, LayerShaderPathResolver resolver = {},
        LayerShaderLimits limits = {});
    LayerShaderRegistry(const LayerShaderRegistry&) = delete;
    LayerShaderRegistry& operator=(const LayerShaderRegistry&) = delete;
    LayerShaderRegistry(LayerShaderRegistry&&) = delete;
    LayerShaderRegistry& operator=(LayerShaderRegistry&&) = delete;

    // A supplied sink observes file/compile failures and leaves the old program live.
    std::shared_ptr<const LayerShaderProgram> apply(const ScriptTag& tag,
        const std::function<void(std::string_view)>& on_failure = {});
    std::shared_ptr<const LayerShaderProgram> find(std::string_view id) const;
    LayerShaderPropertyUpdate prepare_properties(const ScriptTag& tag,
        const LayerShaderBinding& retained = {}, LayerShaderTextureReader reader = {}) const;
    LayerShaderDrawBinding prepare_draw(const LayerShaderBinding& binding) const;
    std::shared_ptr<const LayerShaderDrawBinding> prepare_retained_draw(const LayerShaderBinding& binding) const;
    // Typed direct setter transport uses the same byte/retention admission as tags.
    void validate_properties(const LayerShaderBinding& binding) const;
    std::size_t size() const;
    std::size_t source_bytes() const;
    void clear();
    void copy_programs_from(const LayerShaderRegistry& other);
    void swap_programs(LayerShaderRegistry& other) noexcept;

private:
    void require_owner() const;
    void validate_binding(const LayerShaderBinding& binding) const;
    std::shared_ptr<const Resources> resources_;
    LayerShaderCompiler compiler_;
    LayerShaderPathResolver resolver_;
    LayerShaderLimits limits_;
    const std::thread::id owner_ = std::this_thread::get_id();
    std::map<std::string, std::shared_ptr<const LayerShaderProgram>, std::less<>> programs_;
    std::size_t source_bytes_ = 0;
    std::uint64_t generation_ = 0;
    mutable bool mutating_ = false;
};
} // namespace selenis
