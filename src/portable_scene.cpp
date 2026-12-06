// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_scene.hpp"
#include "portable_value_io.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t maximum_capture_ids = 2 * Scene::maximum_checkpoint_nodes;
constexpr std::size_t maximum_union_mask_bytes = 2 * PortableSceneLimits::maximum_payload_bytes;
void limits_valid(PortableSceneLimits limits) {
    if (!limits.payload_bytes || limits.payload_bytes > PortableSceneLimits::maximum_payload_bytes
        || !limits.max_nodes || limits.max_nodes > Scene::maximum_checkpoint_nodes
        || !limits.max_depth || limits.max_depth > 64 || !limits.max_programs || limits.max_programs > 256
        || !limits.max_envelope_objects || !limits.max_envelope_bytes)
        throw std::invalid_argument("invalid portable scene limits");
}
bool letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
void identifier(std::string_view value, std::size_t maximum, bool empty = false) {
    if (value.empty()) { if (empty) return; throw std::invalid_argument("empty portable scene identifier"); }
    if (value.size() > maximum || !letter(value.front())
        || !std::all_of(value.begin(), value.end(), [](char c) { return letter(c) || (c >= '0' && c <= '9'); }))
        throw std::invalid_argument("portable scene identifier is outside the ASCII subset");
}
void shader_name(std::string_view value) {
    if (value.empty() || value.size() > 1024
        || std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        throw std::invalid_argument("portable shader name is outside its byte bounds");
}
void uniform(std::string_view name) {
    identifier(name, 1024);
    if (name == "id" || name == "shader" || name == "shaderconstant" || name == "shadertexture")
        throw std::invalid_argument("portable shader uniform conflicts with a command field");
}
void shader_source(std::string_view id, std::string_view resource, std::string_view fragment,
                   LayerShaderLanguage language) {
    shader_name(id); shader_name(resource);
    if ((language != LayerShaderLanguage::glsl_es && language != LayerShaderLanguage::hlsl)
        || resource_key(resource) != resource || layer_shader_language(resource) != language)
        throw std::invalid_argument("portable shader source language/resource differs");
    if (fragment.empty() || fragment.find('\0') != fragment.npos)
        throw std::invalid_argument("portable shader source must be nonempty and NUL-free");
    if (fragment.size() > LayerShaderLimits{}.max_source_bytes)
        throw std::length_error("portable shader source byte budget exceeded");
}
void rectangle(const std::optional<PixelRect>& value, bool positive = false) {
    if (value && (value->width < (positive ? 1 : 0) || value->height < (positive ? 1 : 0)))
        throw std::invalid_argument("portable scene pixel rectangle has an invalid extent");
}
void mask_descriptor(unsigned width, unsigned height, std::string_view requested,
                     std::string_view resolved, std::size_t bytes) {
    const auto dimension = RenderLimits{}.max_dimension;
    if (!width || !height || width > dimension || height > dimension
        || std::size_t(width) > std::numeric_limits<std::size_t>::max()/height
        || (bytes != 0 && bytes != std::size_t(width)*height))
        throw std::invalid_argument("inconsistent or oversized portable ordinary mask");
    for (const auto name : {requested,resolved})
        if (name.size() > 1024 || name.find('\0') != name.npos)
            throw std::invalid_argument("invalid portable ordinary mask resource description");
}
std::string_view mask_values(const std::vector<unsigned char>& values) {
    return {reinterpret_cast<const char*>(values.data()),values.size()};
}
template<class Writer, class Mask> void write_mask(Writer& out, PortableSceneMaskId id, const Mask& mask) {
    out.number(id,8); out.number(mask.width,4); out.number(mask.height,4);
    out.text(mask.requested_resource); out.text(mask.resolved_resource); out.text(mask_values(mask.values));
}
void logical_kind(SceneLogicalEnvelopeKind kind) {
    switch (kind) {
    case SceneLogicalEnvelopeKind::text_current_page:
    case SceneLogicalEnvelopeKind::anime_key0:
    case SceneLogicalEnvelopeKind::video_selected_ilayer:
    case SceneLogicalEnvelopeKind::ui_content: break;
    default: throw std::invalid_argument("unknown portable logical envelope producer kind");
    }
}
void logical_envelope(const SceneLogicalEnvelope& descriptor,PortableSceneLimits limits,std::size_t scene_depth,
                      std::size_t& objects,std::size_t& bytes) {
    logical_kind(descriptor.kind);
    if (descriptor.objects.size()>limits.max_envelope_objects-objects
        || sizeof(SceneLogicalEnvelope)>limits.max_envelope_bytes-bytes)
        throw std::length_error("portable logical envelope object/metadata budget exceeded");
    objects+=descriptor.objects.size(); bytes+=sizeof(SceneLogicalEnvelope);
    if (descriptor.objects.capacity()>(limits.max_envelope_bytes-bytes)/sizeof(SceneLogicalEnvelopeObject))
        throw std::length_error("portable logical envelope metadata budget exceeded");
    bytes+=descriptor.objects.capacity()*sizeof(SceneLogicalEnvelopeObject);
    std::vector<std::size_t> depths;
    depths.reserve(descriptor.objects.size());
    for (std::size_t index=0;index<descriptor.objects.size();++index) {
        const auto& object=descriptor.objects[index];
        validate_affine(object.transform);
        for (auto value : {object.width,object.height})
            if (!std::isfinite(value) || std::abs(value)>std::numeric_limits<float>::max())
                throw std::invalid_argument("nonfinite or nonrepresentable portable logical getter dimension");
        if (object.parent!=UINT32_MAX && object.parent>=index)
            throw std::invalid_argument("portable logical envelope parent must precede child");
        const auto depth=object.parent==UINT32_MAX ? scene_depth+1 : depths[object.parent]+1;
        if (depth>limits.max_depth) throw std::length_error("portable logical envelope combined depth budget exceeded");
        depths.push_back(depth);
    }
}
void float_rectangle(const std::optional<FloatRect>& value) {
    if (!value) return;
    for (const auto component : {value->x, value->y, value->width, value->height})
        if (!std::isfinite(component) || std::abs(component) > 1000000)
            throw std::invalid_argument("portable scene fractional rectangle exceeds finite coordinate bounds");
    if (value->width < 0 || value->height < 0)
        throw std::invalid_argument("portable scene floating rectangle has negative extent");
}
void validate_source_crops(const PortableSceneNode& node, unsigned width, unsigned height) {
    if (node.source && (std::uint64_t(node.source->x) + node.source->width > width
        || std::uint64_t(node.source->y) + node.source->height > height))
        throw std::invalid_argument("portable source exceeds its bound image");
    if (node.source_rectangle && (node.source_rectangle->x + node.source_rectangle->width > width
        || node.source_rectangle->y + node.source_rectangle->height > height))
        throw std::invalid_argument("portable fractional source exceeds its bound image");
    if (node.requested_source_rectangle) {
        auto expected = intersect_rectangles(*node.requested_source_rectangle,
            {0, 0, double(width), double(height)});
        if (!expected.width || !expected.height) expected = {0, 0, 0, 0};
        const auto& actual = *node.source_rectangle;
        if (actual.x != expected.x || actual.y != expected.y
            || actual.width != expected.width || actual.height != expected.height)
            throw std::invalid_argument("portable fractional source differs from its safe requested intersection");
    }
    if (node.requested_source) {
        auto expected = intersect_pixels(*node.requested_source, {0, 0, int(width), int(height)});
        if (!expected.width || !expected.height) expected = {0, 0, 0, 0};
        const auto& actual = *node.source;
        if (actual.x != expected.x || actual.y != expected.y
            || actual.width != expected.width || actual.height != expected.height)
            throw std::invalid_argument("portable source differs from its safe requested intersection");
    }
}
void node_value(const PortableSceneNode& node, std::uint32_t version) {
    const bool cold = node.kind == SceneNodeKind::emote_pending;
    const bool can_crop = node.kind == SceneNodeKind::image || cold;
    validate_affine(node.properties.transform); validate_color(node.properties.tint);
    if (node.matrix_cache) {
        if (version < 8) throw std::invalid_argument("portable held matrix requires version eight");
        validate_layer_matrix_cache(*node.matrix_cache);
    }
    if (version < 6 && !node.properties.transform_active)
        throw std::invalid_argument("portable scene inactive transform requires version six");
    if (!std::isfinite(node.properties.opacity) || std::abs(node.properties.opacity) > 1000000
        || (version < 5 && (node.properties.opacity < 0 || node.properties.opacity > 1)))
        throw std::invalid_argument("portable scene raw opacity is outside its version bounds");
    validate_layer_render_style(node.style);
    if (version < 7 && node.logical_envelope && node.logical_envelope->kind == SceneLogicalEnvelopeKind::ui_content)
        throw std::invalid_argument("portable UI content requires version seven");
    float_rectangle(node.source_rectangle); float_rectangle(node.requested_source_rectangle);
    float_rectangle(node.intermediate.local_rectangle);
    if (version < 5 && (node.source_rectangle || node.requested_source_rectangle
        || node.intermediate.local_rectangle || node.style.mode != LayerBlendMode::normal
        || node.style.color_key || node.style.mask_vague != -1 || node.style.mask_step
        || node.style.negative || node.style.grayscale))
        throw std::invalid_argument("portable scene extended values require version five");
    if (node.source_rectangle && (!can_crop
        || node.source_rectangle->x < 0 || node.source_rectangle->y < 0))
        throw std::invalid_argument("portable floating source requires a nonnegative image intersection");
    if (node.requested_source_rectangle && (!can_crop
        || !node.source_rectangle || node.requested_source || node.requested_source_rectangle->width <= 0
        || node.requested_source_rectangle->height <= 0))
        throw std::invalid_argument("portable requested floating source requires a positive image rectangle");
    const auto& sibling = node.properties.sibling_name;
    if (sibling.size() > 767 || (!sibling.empty() && !sibling_identifier(sibling)))
        throw std::invalid_argument("portable scene sibling name exceeds the ASCII identifier subset");
    if (!valid_sibling_key(node.properties.sibling_kind, node.properties.z, node.properties.sibling_name)
        || (version < 9 && node.properties.sibling_kind == SiblingKeyKind::empty))
        throw std::invalid_argument("portable scene sibling kind and key differ or require version nine");
    rectangle(node.properties.clip); rectangle(node.source); validate_sampling(node.sampling);
    if (node.source && (node.source->x < 0 || node.source->y < 0))
        throw std::invalid_argument("portable scene source crop origin must be nonnegative");
    if (node.requested_source) {
        const auto requested = *node.requested_source;
        if (!can_crop || !node.source
            || requested.x < -1000000 || requested.x > 1000000
            || requested.y < -1000000 || requested.y > 1000000
            || requested.width <= 0 || requested.width > 1000000
            || requested.height <= 0 || requested.height > 1000000)
            throw std::invalid_argument("portable requested crop requires a bounded positive image rectangle");
        const auto actual = *node.source;
        if ((!actual.width || !actual.height)
            && (actual.x || actual.y || actual.width || actual.height))
            throw std::invalid_argument("portable empty requested crop must have a canonical actual source");
    }
    const auto& intermediate = node.intermediate;
    if (intermediate.raw_format != 1 && intermediate.raw_format != 2)
        throw std::invalid_argument("unknown portable scene intermediate format");
    rectangle(intermediate.local_extent);
    if (node.surface_format > 2 || (node.ordinary_mask && node.surface_format == 0))
        throw std::invalid_argument("unsupported portable foreground surface format");
    if (node.shader && (node.ordinary_mask || (intermediate.enabled && intermediate.mask)))
        throw std::invalid_argument("portable ordinary masks cannot combine with an active custom shader");
    if (node.kind != SceneNodeKind::group && (intermediate.enabled || intermediate.raw_format != 2
        || intermediate.local_extent || intermediate.local_rectangle || intermediate.mask || node.logical_envelope))
        throw std::invalid_argument("portable scene intermediate state requires a group");
    switch (node.kind) {
    case SceneNodeKind::group:
        if (node.image || node.source || node.source_rectangle || node.ordinary_mask || node.bounds.x != 0 || node.bounds.y != 0
            || node.bounds.width != 0 || node.bounds.height != 0)
            throw std::invalid_argument("portable scene group cannot carry drawable geometry");
        break;
    case SceneNodeKind::solid:
        if (node.image || node.source || node.source_rectangle) throw std::invalid_argument("portable scene solid cannot carry image data");
        break;
    case SceneNodeKind::emote_pending: {
        if (version < 10) throw std::invalid_argument("cold E-mote canvas requires portable scene version ten");
        const auto dimension = [](double value) { return value >= 1 && value <= 8192 && value == std::floor(value); };
        if (node.image || node.ordinary_mask || !dimension(node.bounds.width) || !dimension(node.bounds.height))
            throw std::invalid_argument("invalid portable cold E-mote canvas");
        validate_source_crops(node, static_cast<unsigned>(node.bounds.width), static_cast<unsigned>(node.bounds.height));
        break;
    }
    case SceneNodeKind::image:
        if (!node.image) throw std::invalid_argument("portable scene image has no archive image ID");
        break;
    default: throw std::invalid_argument("unknown portable scene node kind");
    }
    DrawQuad shape; shape.bounds = node.bounds; shape.transform = node.properties.transform;
    // Geometry validation does not pretend a placeholder texture is a resource.
    validate_draw_list({1, 1, {0,0,0,0}, {shape}});
}
void shader_binding(const PortableSceneShaderBinding& shader) {
    const LayerShaderLimits limits;
    if (shader.constants.size() > limits.max_constants || shader.textures.size() > limits.max_textures)
        throw std::length_error("portable shader binding count budget exceeded");
    std::set<std::string_view> names;
    std::size_t values = 0;
    for (const auto& constant : shader.constants) {
        uniform(constant.name);
        if (!names.insert(constant.name).second) throw std::invalid_argument("duplicate portable shader binding name");
        if (constant.values.empty() || constant.values.size() > limits.max_values_per_constant
            || constant.values.size() > limits.max_total_constant_values - values)
            throw std::length_error("portable shader binding float budget exceeded");
        values += constant.values.size();
        for (float value : constant.values) if (!std::isfinite(value))
            throw std::invalid_argument("nonfinite portable shader constant");
    }
    for (const auto& texture : shader.textures) {
        uniform(texture.name); shader_name(texture.resource);
        if (!texture.image || !names.insert(texture.name).second)
            throw std::invalid_argument("missing image or duplicate portable shader sampler");
    }
}
void structure(const PortableSceneState& state, PortableSceneLimits limits) {
    limits_valid(limits);
    if ((state.version < 1 || state.version > PortableSceneState::current_version)
        || !state.next_sequence)
        throw std::invalid_argument("unsupported portable scene version/creation high-water mark");
    if (state.nodes.size() > limits.max_nodes || state.programs.size() > limits.max_programs
        || state.masks.size() > 2*limits.max_nodes)
        throw std::length_error("portable scene node/program count budget exceeded");
    if (state.version < 3 && !state.masks.empty())
        throw std::invalid_argument("portable scene v1/v2 cannot carry a mask table");
    std::map<PortableSceneNodeId, const PortableSceneNode*> nodes;
    std::map<PortableSceneNodeId, std::vector<PortableSceneNodeId>> children;
    std::set<std::uint64_t> sequences, programs, used_programs;
    std::map<PortableSceneMaskId,const PortableSceneMask*> masks;
    std::set<PortableSceneMaskId> used_masks;
    for (const auto& mask : state.masks)
        if (!mask.id || !masks.emplace(mask.id,&mask).second)
            throw std::invalid_argument("zero or duplicate portable ordinary mask ID");
    for (const auto& program : state.programs)
        if (!program.id || !programs.insert(program.id).second)
            throw std::invalid_argument("zero or duplicate portable shader program ID");
    for (const auto& node : state.nodes) {
        if (state.version == 1 && node.requested_source)
            throw std::invalid_argument("portable scene v1 cannot carry a requested crop");
        if (state.version < 3 && (node.intermediate.mask || node.ordinary_mask || node.surface_format != 2))
            throw std::invalid_argument("portable scene v1/v2 cannot carry mask or surface-format metadata");
        if (state.version<4 && node.logical_envelope)
            throw std::invalid_argument("legacy portable scene cannot silently drop a logical envelope");
        for (const auto id : {node.intermediate.mask,node.ordinary_mask}) if (id) {
            if (!masks.count(id)) throw std::invalid_argument("unknown portable ordinary mask reference");
            used_masks.insert(id);
        }
        if (node.ordinary_mask && masks.at(node.ordinary_mask)->values.empty())
            throw std::invalid_argument("portable leaf ordinary mask requires alpha8 pixels");
        if (!node.id || !node.sequence || node.sequence >= state.next_sequence
            || !sequences.insert(node.sequence).second || !nodes.emplace(node.id, &node).second)
            throw std::invalid_argument("zero/duplicate portable scene identity or creation sequence");
        children[node.parent].push_back(node.id);
        if (node.shader) {
            if (!programs.count(node.shader->program)) throw std::invalid_argument("unknown portable shader program reference");
            used_programs.insert(node.shader->program);
        }
    }
    if (used_programs.size() != programs.size()) throw std::invalid_argument("unused portable shader program descriptor");
    if (used_masks.size() != masks.size()) throw std::invalid_argument("unused portable ordinary mask descriptor");
    for (const auto& node : state.nodes) {
        if (node.parent && !nodes.count(node.parent)) throw std::invalid_argument("unknown portable scene parent ID");
        if (node.ordinary_mask && node.kind==SceneNodeKind::solid) {
            const auto& mask=*masks.at(node.ordinary_mask);
            if (mask.width!=node.bounds.width || mask.height!=node.bounds.height)
                throw std::invalid_argument("portable solid foreground dimensions differ from ordinary mask");
        }
        if (node.shader && node.kind == SceneNodeKind::group && !children[node.id].empty() && !node.intermediate.enabled)
            throw std::invalid_argument("portable shader group children require an intermediate consumer");
    }
    struct Visit { PortableSceneNodeId id; std::size_t depth; Affine2D world; };
    std::vector<Visit> pending;
    for (auto id : children[0]) pending.push_back({id, 1, {}});
    std::size_t visited = 0;
    std::size_t envelope_objects=0,envelope_bytes=0;
    while (!pending.empty()) {
        const auto visit = pending.back(); pending.pop_back();
        if (++visited > nodes.size() || visit.depth > limits.max_depth)
            throw std::length_error("portable scene graph depth budget exceeded");
        const auto& node = *nodes.at(visit.id);
        if (node.logical_envelope)
            logical_envelope(*node.logical_envelope,limits,visit.depth,envelope_objects,envelope_bytes);
        const auto world = compose_affine(visit.world, node.properties.transform);
        // Preserve the full affine state. Whether a frame-coordinate clip can
        // enter a local offscreen pass is decided by Scene's actual flatten;
        // archival admission does not silently approximate that clip domain.
        DrawQuad shape; shape.bounds = node.bounds; shape.transform = world;
        validate_draw_list({1,1,{0,0,0,0},{shape}});
        for (auto id : children[visit.id]) pending.push_back({id, visit.depth + 1, world});
    }
    if (visited != nodes.size()) throw std::invalid_argument("cyclic portable scene graph");
}
void descriptors(const PortableSceneState& state) {
    for (const auto& mask : state.masks)
        mask_descriptor(mask.width,mask.height,mask.requested_resource,mask.resolved_resource,mask.values.size());
    std::size_t source_bytes = 0;
    for (const auto& program : state.programs) {
        shader_source(program.shader_id, program.resource, program.fragment, program.language);
        if (program.fragment.size() > LayerShaderLimits{}.max_total_source_bytes - source_bytes)
            throw std::length_error("portable shader global source budget exceeded");
        source_bytes += program.fragment.size();
    }
    for (const auto& node : state.nodes) { node_value(node,state.version); if (node.shader) shader_binding(*node.shader); }
}
template<class Writer> void write_rect(Writer& out, const std::optional<PixelRect>& rect) {
    out.number(bool(rect), 1);
    if (rect) for (auto value : {rect->x, rect->y, rect->width, rect->height})
        out.number(static_cast<std::uint32_t>(value), 4);
}
template<class Writer> void write_float_rect(Writer& out, const std::optional<FloatRect>& rect) {
    out.number(bool(rect),1);
    if (rect) for (auto value : {rect->x,rect->y,rect->width,rect->height}) out.real(value);
}
std::optional<FloatRect> read_float_rect(portable_detail::ValueReader& in) {
    if (!in.boolean()) return {};
    return FloatRect{in.real(),in.real(),in.real(),in.real()};
}
template<class Writer> void write_state(Writer& out, const PortableSceneState& state) {
    out.number(state.version, 4); out.number(state.next_sequence, 8); out.number(state.programs.size(), 4);
    for (const auto& program : state.programs) {
        out.number(program.id, 8); out.number(static_cast<unsigned>(program.language), 1);
        out.text(program.shader_id); out.text(program.resource); out.text(program.fragment);
    }
    out.number(state.nodes.size(), 4);
    for (const auto& node : state.nodes) {
        out.number(node.id, 8); out.number(node.parent, 8); out.number(node.sequence, 8);
        out.number(static_cast<unsigned>(node.kind), 1);
        const auto& p = node.properties; const auto& t = p.transform;
        for (double value : {t.a,t.b,t.c,t.d,t.tx,t.ty,p.tint.r,p.tint.g,p.tint.b,p.tint.a,p.opacity}) out.real(value);
        out.number(p.visible, 1); out.number(static_cast<std::uint32_t>(p.z), 4); write_rect(out, p.clip); out.text(p.sibling_name);
        for (double value : {node.bounds.x,node.bounds.y,node.bounds.width,node.bounds.height}) out.real(value);
        out.number(node.image, 8); write_rect(out, node.source); out.number(static_cast<unsigned>(node.sampling), 1);
        out.number(node.intermediate.enabled, 1); out.number(node.intermediate.raw_format, 4); write_rect(out,node.intermediate.local_extent);
        out.number(bool(node.shader), 1);
        if (node.shader) {
            out.number(node.shader->program, 8); out.number(node.shader->constants.size(), 4);
            for (const auto& constant : node.shader->constants) {
                out.text(constant.name); out.number(constant.values.size(), 4);
                for (float value : constant.values) out.scalar(value);
            }
            out.number(node.shader->textures.size(), 4);
            for (const auto& texture : node.shader->textures) { out.text(texture.name); out.text(texture.resource); out.number(texture.image,8); }
        }
        if (state.version >= 2) write_rect(out,node.requested_source);
        if (state.version >= 3) {
            out.number(node.intermediate.mask,8); out.number(node.ordinary_mask,8); out.number(node.surface_format,4);
        }
        if (state.version>=4) {
            out.number(bool(node.logical_envelope),1);
            if (node.logical_envelope) {
                const auto& descriptor=*node.logical_envelope;
                out.number(static_cast<unsigned>(descriptor.kind),1); out.number(descriptor.objects.size(),4);
                for (const auto& object : descriptor.objects) {
                    out.number(object.parent,4);
                    const auto& t=object.transform;
                    for (double value : {t.a,t.b,t.c,t.d,t.tx,t.ty,object.width,object.height}) out.real(value);
                    out.number(object.contributes_rectangle,1);
                }
            }
        }
        if (state.version>=5) {
            out.number(static_cast<unsigned>(node.style.mode),1); out.number(node.style.color_key,4);
            out.number(static_cast<std::uint32_t>(node.style.mask_vague),4);
            out.number(static_cast<std::uint32_t>(node.style.mask_step),4);
            out.number(node.style.negative,1); out.number(node.style.grayscale,1);
            write_float_rect(out,node.source_rectangle); write_float_rect(out,node.requested_source_rectangle);
            write_float_rect(out,node.intermediate.local_rectangle);
        }
        if (state.version>=6) out.number(p.transform_active,1);
        if (state.version>=8) {
            out.number(node.matrix_cache.has_value(),1);
            if (node.matrix_cache) for (const auto& matrix : {node.matrix_cache->forward,node.matrix_cache->inverse})
                for (double value : {matrix.a,matrix.b,matrix.c,matrix.d,matrix.tx,matrix.ty}) out.real(value);
        }
        if (state.version>=9) out.number(static_cast<unsigned>(p.sibling_kind),1);
    }
    if (state.version >= 3) {
        out.number(state.masks.size(),4);
        for (const auto& mask : state.masks) write_mask(out,mask.id,mask);
    }
}
std::optional<PixelRect> read_rect(portable_detail::ValueReader& in) {
    if (!in.boolean()) return {};
    return PixelRect{in.integer(),in.integer(),in.integer(),in.integer()};
}
// The first pass retains only bounded scalar topology and views of input names;
// Large shader sources/value arrays and mask pixels are owned only after
// the complete wire topology and descriptors validate in the first pass.
PortableSceneState read_state(portable_detail::ValueReader& in, PortableSceneLimits limits, bool owning) {
    PortableSceneState state;
    state.version = static_cast<std::uint32_t>(in.number(4)); state.next_sequence = in.number(8);
    if (state.version<1 || state.version>PortableSceneState::current_version)
        throw std::invalid_argument("unsupported portable scene wire version");
    const auto programs = in.number(4);
    if (programs > limits.max_programs) throw std::length_error("portable scene wire program count budget exceeded");
    std::size_t source_bytes = 0; state.programs.reserve(static_cast<std::size_t>(programs));
    for (std::uint64_t i = 0; i < programs; ++i) {
        PortableSceneShaderProgram program;
        program.id = in.number(8); program.language = static_cast<LayerShaderLanguage>(in.number(1));
        const auto id = in.text(1024), resource = in.text(1024), fragment = in.text(LayerShaderLimits{}.max_source_bytes);
        shader_source(id, resource, fragment, program.language);
        if (fragment.size() > LayerShaderLimits{}.max_total_source_bytes - source_bytes)
            throw std::length_error("portable shader wire total source budget exceeded");
        source_bytes += fragment.size();
        if (owning) { program.shader_id = id; program.resource = resource; program.fragment = fragment; }
        state.programs.push_back(std::move(program));
    }
    const auto nodes = in.number(4);
    const auto minimum_node_bytes = state.version == 1 ? 172 : state.version == 2 ? 173
        : state.version == 3 ? 193 : state.version == 4 ? 194 : state.version == 5 ? 212 : state.version < 8 ? 213 : state.version == 8 ? 214 : 215;
    if (nodes > limits.max_nodes || nodes > in.remaining() / minimum_node_bytes)
        throw std::length_error("portable scene wire node count/truncation budget exceeded");
    state.nodes.reserve(static_cast<std::size_t>(nodes));
    std::size_t envelope_objects=0,envelope_bytes=0;
    for (std::uint64_t i = 0; i < nodes; ++i) {
        PortableSceneNode node;
        node.id = in.number(8); node.parent = in.number(8); node.sequence = in.number(8);
        node.kind = static_cast<SceneNodeKind>(in.number(1));
        auto& p = node.properties;
        p.transform = {in.real(),in.real(),in.real(),in.real(),in.real(),in.real()};
        p.tint = {in.real(),in.real(),in.real(),in.real()}; p.opacity = in.real();
        p.visible = in.boolean(); p.z = in.integer(); p.clip = read_rect(in);
        const auto sibling = in.text(767);
        if (!sibling.empty() && !sibling_identifier(sibling))
            throw std::invalid_argument("portable scene sibling name exceeds the ASCII identifier subset");
        if (owning) p.sibling_name = sibling;
        node.bounds = {in.real(),in.real(),in.real(),in.real()};
        node.image = in.number(8); node.source = read_rect(in); node.sampling = static_cast<Sampling>(in.number(1));
        node.intermediate.enabled = in.boolean(); node.intermediate.raw_format = static_cast<unsigned>(in.number(4));
        node.intermediate.local_extent = read_rect(in);
        if (in.boolean()) {
            node.shader.emplace(); node.shader->program = in.number(8);
            const auto constants = in.number(4);
            if (constants > LayerShaderLimits{}.max_constants) throw std::length_error("portable shader wire constant count exceeded");
            std::set<std::string_view> names; std::size_t values = 0;
            for (std::uint64_t c = 0; c < constants; ++c) {
                const auto name = in.text(1024); uniform(name);
                if (!names.insert(name).second) throw std::invalid_argument("duplicate portable shader wire uniform");
                const auto count = in.number(4);
                if (!count || count > LayerShaderLimits{}.max_values_per_constant
                    || count > LayerShaderLimits{}.max_total_constant_values - values)
                    throw std::length_error("portable shader wire constant value budget exceeded");
                values += static_cast<std::size_t>(count);
                LayerShaderConstant constant;
                if (owning) { constant.name = name; constant.values.reserve(static_cast<std::size_t>(count)); }
                for (std::uint64_t v = 0; v < count; ++v) {
                    const auto value = in.scalar();
                    if (!std::isfinite(value)) throw std::invalid_argument("nonfinite portable shader wire constant");
                    if (owning) constant.values.push_back(value);
                }
                if (owning) node.shader->constants.push_back(std::move(constant));
            }
            const auto textures = in.number(4);
            if (textures > LayerShaderLimits{}.max_textures) throw std::length_error("portable shader wire sampler count exceeded");
            for (std::uint64_t t = 0; t < textures; ++t) {
                const auto name = in.text(1024), resource = in.text(1024); uniform(name); shader_name(resource);
                const auto image = in.number(8);
                if (!image || !names.insert(name).second) throw std::invalid_argument("invalid portable shader wire sampler");
                if (owning) node.shader->textures.push_back({std::string(name),std::string(resource),image});
            }
        }
        if (state.version >= 2) node.requested_source = read_rect(in);
        if (state.version >= 3) {
            node.intermediate.mask=in.number(8); node.ordinary_mask=in.number(8);
            node.surface_format=static_cast<unsigned>(in.number(4));
        }
        if (state.version>=4 && in.boolean()) {
            node.logical_envelope.emplace();
            auto& descriptor=*node.logical_envelope;
            descriptor.kind=static_cast<SceneLogicalEnvelopeKind>(in.number(1));
            logical_kind(descriptor.kind);
            const auto count=in.number(4);
            if (count>limits.max_envelope_objects-envelope_objects || count>in.remaining()/69
                || sizeof(SceneLogicalEnvelope)>limits.max_envelope_bytes-envelope_bytes)
                throw std::length_error("portable logical envelope wire count/truncation budget exceeded");
            envelope_objects+=static_cast<std::size_t>(count); envelope_bytes+=sizeof(SceneLogicalEnvelope);
            if (count>(limits.max_envelope_bytes-envelope_bytes)/sizeof(SceneLogicalEnvelopeObject))
                throw std::length_error("portable logical envelope wire metadata budget exceeded");
            envelope_bytes+=static_cast<std::size_t>(count)*sizeof(SceneLogicalEnvelopeObject);
            descriptor.objects.reserve(static_cast<std::size_t>(count));
            std::vector<std::size_t> depths; depths.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t object=0;object<count;++object) {
                SceneLogicalEnvelopeObject value;
                value.parent=static_cast<std::uint32_t>(in.number(4));
                value.transform={in.real(),in.real(),in.real(),in.real(),in.real(),in.real()};
                value.width=in.real(); value.height=in.real(); value.contributes_rectangle=in.boolean();
                validate_affine(value.transform);
                for (auto dimension : {value.width,value.height})
                    if (!std::isfinite(dimension) || std::abs(dimension)>std::numeric_limits<float>::max())
                        throw std::invalid_argument("invalid portable logical wire getter dimension");
                if (value.parent!=UINT32_MAX && value.parent>=object)
                    throw std::invalid_argument("portable logical wire parent must precede child");
                const auto depth=value.parent==UINT32_MAX ? std::size_t(1) : depths[value.parent]+1;
                if (depth>limits.max_depth) throw std::length_error("portable logical wire relative depth budget exceeded");
                depths.push_back(depth);
                descriptor.objects.push_back(value);
            }
        }
        if (state.version>=5) {
            node.style.mode=static_cast<LayerBlendMode>(in.number(1)); node.style.color_key=static_cast<std::uint32_t>(in.number(4));
            node.style.mask_vague=in.integer(); node.style.mask_step=in.integer();
            node.style.negative=in.boolean(); node.style.grayscale=in.boolean();
            node.source_rectangle=read_float_rect(in); node.requested_source_rectangle=read_float_rect(in);
            node.intermediate.local_rectangle=read_float_rect(in);
        }
        if (state.version>=6) p.transform_active=in.boolean();
        if (state.version>=8 && in.boolean()) {
            node.matrix_cache.emplace();
            node.matrix_cache->forward={in.real(),in.real(),in.real(),in.real(),in.real(),in.real()};
            node.matrix_cache->inverse={in.real(),in.real(),in.real(),in.real(),in.real(),in.real()};
        }
        const auto sibling_kind = state.version >= 9 ? static_cast<SiblingKeyKind>(in.number(1))
            : sibling.empty() ? SiblingKeyKind::numeric : SiblingKeyKind::identifier;
        if (!valid_sibling_key(sibling_kind, p.z, sibling)
            || (state.version < 9 && sibling_kind == SiblingKeyKind::empty))
            throw std::invalid_argument("invalid portable scene sibling kind");
        if (owning) p.sibling_kind = sibling_kind;
        node_value(node,state.version); state.nodes.push_back(std::move(node));
    }
    if (state.version >= 3) {
        const auto count=in.number(4);
        if (count > 2*limits.max_nodes || count > in.remaining()/29)
            throw std::length_error("portable scene wire mask count/truncation budget exceeded");
        state.masks.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i=0; i<count; ++i) {
            PortableSceneMask mask; mask.id=in.number(8);
            mask.width=static_cast<unsigned>(in.number(4)); mask.height=static_cast<unsigned>(in.number(4));
            const auto requested=in.text(1024), resolved=in.text(1024), values=in.text(limits.payload_bytes);
            mask_descriptor(mask.width,mask.height,requested,resolved,values.size());
            if (owning) {
                mask.requested_resource=requested; mask.resolved_resource=resolved;
                mask.values.assign(values.begin(),values.end());
            }
            state.masks.push_back(std::move(mask));
        }
    }
    if (in.remaining()) throw std::invalid_argument("portable scene payload has trailing bytes");
    structure(state, limits); return state;
}
void capture_mapping(const PortableSceneCaptureBindings& captured) {
    if (!captured.next_id || captured.next_id > maximum_capture_ids + 1 || captured.nodes.size() > maximum_capture_ids)
        throw std::length_error("portable scene capture ID budget exceeded");
    std::set<PortableSceneNodeId> ids;
    for (const auto& entry : captured.nodes)
        if (!entry.first || !entry.second || entry.second >= captured.next_id || !ids.insert(entry.second).second)
            throw std::invalid_argument("invalid portable scene source/archive mapping");
    if (!captured.next_mask_id || captured.next_mask_id > maximum_capture_ids+1
        || captured.masks.size() > maximum_capture_ids)
        throw std::length_error("portable scene capture mask ID budget exceeded");
    ids.clear(); std::set<const OrdinaryMaskImage*> pointers; std::size_t retained_bytes=0;
    for (const auto& entry : captured.masks) {
        if (!entry.first || !entry.second || entry.second >= captured.next_mask_id
            || !ids.insert(entry.second).second || !pointers.insert(entry.first.get()).second)
            throw std::invalid_argument("invalid portable scene source/archive mask mapping");
        validate_ordinary_mask_image(*entry.first);
        for (const auto bytes : {entry.first->values.capacity(),entry.first->requested_resource.capacity(),
                                 entry.first->resolved_resource.capacity()}) {
            if (bytes > maximum_union_mask_bytes-retained_bytes)
                throw std::length_error("portable scene capture retained mask capacity budget exceeded");
            retained_bytes+=bytes;
        }
    }
}
bool same_mask(const OrdinaryMaskImage& owner, const PortableSceneMask& archived) {
    return owner.width==archived.width && owner.height==archived.height
        && owner.extent_only==archived.values.empty()
        && owner.requested_resource==archived.requested_resource
        && owner.resolved_resource==archived.resolved_resource && owner.values==archived.values;
}
std::map<PortableSceneMaskId,std::shared_ptr<const OrdinaryMaskImage>> resolve_masks(
    const PortableSceneState& state, const PortableSceneBindings& bindings, PortableSceneLimits limits) {
    std::map<PortableSceneMaskId,std::shared_ptr<const OrdinaryMaskImage>> result;
    if (!bindings.masks.empty()) {
        // A union table may serve both views. Every entry is bounded and every
        // ID used by this archive must resolve to its complete captured value.
        if (bindings.masks.size() > 2*limits.max_nodes)
            throw std::length_error("portable scene union mask binding count budget exceeded");
        std::set<std::shared_ptr<const OrdinaryMaskImage>,
            std::owner_less<std::shared_ptr<const OrdinaryMaskImage>>> owners;
        std::set<const OrdinaryMaskImage*> pointers;
        portable_detail::ValueSize bytes(2*limits.payload_bytes);
        for (const auto& entry : bindings.masks) {
            if (!entry.first || !entry.second || !owners.insert(entry.second).second
                || !pointers.insert(entry.second.get()).second)
                throw std::invalid_argument("portable ordinary mask binding is zero/null or merges distinct IDs");
            validate_ordinary_mask_image(*entry.second);
            write_mask(bytes,entry.first,*entry.second);
        }
        for (const auto& archived : state.masks) {
            const auto found=bindings.masks.find(archived.id);
            if (found==bindings.masks.end() || !same_mask(*found->second,archived))
                throw std::invalid_argument("portable ordinary mask bindings are incomplete or differ from captured content");
            result.emplace(archived.id,found->second);
        }
    } else for (const auto& archived : state.masks) {
        auto owner=std::make_shared<OrdinaryMaskImage>();
        owner->width=archived.width; owner->height=archived.height; owner->values=archived.values;
        owner->requested_resource=archived.requested_resource; owner->resolved_resource=archived.resolved_resource;
        owner->extent_only=archived.values.empty();
        validate_ordinary_mask_image(*owner);
        result.emplace(archived.id,std::move(owner));
    }
    return result;
}
}

class PortableSceneAccess {
public:
    static SceneEdit stage(const Scene& scene, const std::vector<SceneCheckpointNode>& nodes, std::uint64_t next) {
        return scene.stage_replacement(nodes,next);
    }
};
void PortableSceneCaptureBindings::swap(PortableSceneCaptureBindings& other) noexcept {
    nodes.swap(other.nodes); std::swap(next_id,other.next_id);
    masks.swap(other.masks); std::swap(next_mask_id,other.next_mask_id);
}
PortableSceneState export_portable_scene_state(const Scene& scene,
    PortableImageCapture& images, PortableSceneCaptureBindings& captured,
    PortableSceneLimits limits, PortableSceneImageProvenance provenance,
    const std::set<SceneNodeId>& ui_content_nodes) {
    limits_valid(limits); capture_mapping(captured);
    auto checkpoint = scene.export_checkpoint();
    if (checkpoint.nodes.size() > limits.max_nodes) throw std::length_error("portable scene capture node budget exceeded");
    PortableImageCapture::RollbackGuard images_rollback(images); auto next_capture = captured;
    std::sort(checkpoint.nodes.begin(),checkpoint.nodes.end(),[](const auto& a,const auto& b) { return a.sequence < b.sequence; });
    for (const auto& entry : checkpoint.nodes) {
        if (next_capture.nodes.count(entry.id)) continue;
        if (next_capture.next_id > maximum_capture_ids) throw std::length_error("portable scene union node ID budget exceeded");
        next_capture.nodes.emplace(entry.id,next_capture.next_id++);
    }
    PortableSceneState state; state.next_sequence = checkpoint.next_sequence; state.nodes.reserve(checkpoint.nodes.size());
    std::map<const LayerShaderProgram*, PortableSceneProgramId> programs;
    const auto image = [&](const std::shared_ptr<const RgbaImage>& owned) {
        return owned ? images.add(owned,provenance ? provenance(owned) : PortableImageProvenance{}) : PortableImageId{0};
    };
    std::set<PortableSceneMaskId> stored_masks;
    portable_detail::ValueSize mask_bytes(limits.payload_bytes); mask_bytes.number(0,4);
    const auto mask = [&](const std::shared_ptr<const OrdinaryMaskImage>& owned) {
        if (!owned) return PortableSceneMaskId{0};
        validate_ordinary_mask_image(*owned);
        auto found=next_capture.masks.find(owned);
        if (found==next_capture.masks.end()) {
            if (next_capture.next_mask_id > maximum_capture_ids)
                throw std::length_error("portable scene union mask ID budget exceeded");
            found=next_capture.masks.emplace(owned,next_capture.next_mask_id++).first;
        } else if (found->first.get()!=owned.get())
            throw std::invalid_argument("portable mask capture cannot merge different aliasing pointees");
        if (stored_masks.insert(found->second).second) {
            if (state.masks.size() == 2*limits.max_nodes)
                throw std::length_error("portable scene mask count budget exceeded");
            write_mask(mask_bytes,found->second,*owned); // Preflight before owning the pixel copy.
            state.masks.push_back({found->second,owned->width,owned->height,
                owned->requested_resource,owned->resolved_resource,owned->values});
        }
        return found->second;
    };
    for (const auto& entry : checkpoint.nodes) {
        const auto& node = entry.node;
        if (node.logical_envelope && node.logical_envelope->kind == SceneLogicalEnvelopeKind::ui_content) {
            if (!ui_content_nodes.count(entry.id))
                throw std::logic_error("portable scene lacks the actual UI content producer binding");
            state.version = std::max(state.version,std::uint32_t{7});
        }
        PortableSceneNode saved;
        if (node.matrix_cache && !default_layer_matrix_cache(node.matrix_cache->read())) {
            saved.matrix_cache=node.matrix_cache->read();
            state.version=std::max(state.version,std::uint32_t{8});
        }
        if (node.properties.sibling_kind == SiblingKeyKind::empty)
            state.version=std::max(state.version,std::uint32_t{9});
        if (node.kind == SceneNodeKind::emote_pending)
            state.version = std::max(state.version,std::uint32_t{10});
        saved.id = next_capture.nodes.at(entry.id); saved.parent = entry.parent ? next_capture.nodes.at(entry.parent) : 0;
        saved.sequence = entry.sequence; saved.kind = node.kind; saved.properties = node.properties;
        saved.requested_source = node.requested_source; saved.style=node.style;
        saved.source_rectangle=node.source_rectangle; saved.requested_source_rectangle=node.requested_source_rectangle;
        saved.bounds = node.bounds; saved.image = image(node.image); saved.source = node.source; saved.sampling = node.sampling;
        saved.intermediate = {node.intermediate.enabled,node.intermediate.raw_format,node.intermediate.local_extent,
            mask(node.intermediate.mask), node.intermediate.local_rectangle};
        saved.ordinary_mask=mask(node.ordinary_mask); saved.surface_format=node.surface_format;
        if (node.logical_envelope) saved.logical_envelope=*node.logical_envelope;
        if (node.shader) {
            validate_layer_shader_draw_binding(*node.shader);
            const auto* program = node.shader->program.get();
            auto found = programs.find(program);
            if (found == programs.end()) {
                if (state.programs.size() == limits.max_programs) throw std::length_error("portable scene shader program budget exceeded");
                const auto id = state.programs.size() + 1; const auto& source = program->source;
                state.programs.push_back({id,source.id,source.resource,source.fragment,source.language});
                found = programs.emplace(program,id).first;
            }
            saved.shader.emplace(); saved.shader->program = found->second; saved.shader->constants = node.shader->constants;
            for (const auto& texture : node.shader->textures)
                saved.shader->textures.push_back({texture.name,texture.resource,image(texture.image)});
        }
        state.nodes.push_back(std::move(saved));
    }
    (void)portable_scene_payload_bytes(state,limits);
    capture_mapping(next_capture);
    images_rollback.commit(); captured.swap(next_capture); return state;
}
SceneEdit prepare_portable_scene_state(const Scene& target, const PortableSceneState& state,
    const PortableImageBindings& images, const PortableSceneBindings& bindings, PortableSceneLimits limits) {
    (void)portable_scene_payload_bytes(state,limits);
    if (bindings.nodes.size() != state.nodes.size()) throw std::invalid_argument("portable scene node bindings are incomplete/extra");
    std::set<SceneNodeId> destination;
    for (const auto& node : state.nodes) {
        const auto found = bindings.nodes.find(node.id);
        if (found == bindings.nodes.end() || !found->second || !destination.insert(found->second).second)
            throw std::invalid_argument("portable scene destination IDs are missing/zero/merged");
        if (node.image) {
            const auto& image = *images.at(node.image);
            validate_source_crops(node, image.width, image.height);
        }
        if (node.shader) for (const auto& texture : node.shader->textures) (void)images.at(texture.image);
    }
    if (!state.programs.empty() && !bindings.shader)
        throw std::invalid_argument("portable scene shader bindings require an isolated compiled-program resolver");
    auto guard = PortableSceneAccess::stage(target,{},1);
    std::map<PortableSceneProgramId,std::shared_ptr<const LayerShaderProgram>> programs;
    for (const auto& descriptor : state.programs) {
        auto program = bindings.shader(descriptor);
        if (!program || program->source.id != descriptor.shader_id || program->source.resource != descriptor.resource
            || program->source.fragment != descriptor.fragment || program->source.language != descriptor.language)
            throw std::invalid_argument("rebuilt portable shader source differs from captured binding");
        LayerShaderDrawBinding check{program,{}, {}}; validate_layer_shader_draw_binding(check);
        programs.emplace(descriptor.id,std::move(program));
    }
    const auto mask_owners=resolve_masks(state,bindings,limits);
    std::vector<SceneCheckpointNode> nodes; nodes.reserve(state.nodes.size());
    for (const auto& saved : state.nodes) {
        SceneNode node; node.kind = saved.kind; node.properties = saved.properties; node.bounds = saved.bounds;
        if (saved.matrix_cache) node.matrix_cache=std::make_shared<LayerMatrixCache>(*saved.matrix_cache);
        node.image = saved.image ? images.at(saved.image) : nullptr; node.source = saved.source; node.sampling = saved.sampling;
        node.requested_source = saved.requested_source; node.style=saved.style;
        node.source_rectangle=saved.source_rectangle; node.requested_source_rectangle=saved.requested_source_rectangle;
        node.intermediate = {saved.intermediate.enabled,saved.intermediate.raw_format,saved.intermediate.local_extent,
            saved.intermediate.mask ? mask_owners.at(saved.intermediate.mask) : nullptr, saved.intermediate.local_rectangle};
        node.ordinary_mask=saved.ordinary_mask ? mask_owners.at(saved.ordinary_mask) : nullptr;
        node.surface_format=saved.surface_format;
        if (saved.logical_envelope) node.logical_envelope=std::make_shared<const SceneLogicalEnvelope>(*saved.logical_envelope);
        if (saved.shader) {
            auto shader = std::make_shared<LayerShaderDrawBinding>(); shader->program = programs.at(saved.shader->program);
            shader->constants = saved.shader->constants;
            for (const auto& texture : saved.shader->textures)
                shader->textures.push_back({texture.name,texture.resource,images.at(texture.image)});
            validate_layer_shader_draw_binding(*shader); node.shader = std::move(shader);
        }
        nodes.push_back({bindings.nodes.at(saved.id),std::move(node),saved.parent ? bindings.nodes.at(saved.parent) : 0,saved.sequence});
    }
    auto edit = PortableSceneAccess::stage(target,nodes,state.next_sequence);
    if (!target.can_commit_edit(guard)) throw std::logic_error("portable scene destination changed during preparation");
    return edit;
}
void restore_portable_scene_state(Scene& target, const PortableSceneState& state,
    const PortableImageBindings& images, const PortableSceneBindings& bindings, PortableSceneLimits limits) {
    auto edit = prepare_portable_scene_state(target,state,images,bindings,limits);
    if (!target.commit_edit(std::move(edit))) throw std::logic_error("portable scene prepared target is stale");
}
std::size_t portable_scene_payload_bytes(const PortableSceneState& state, PortableSceneLimits limits) {
    structure(state,limits); descriptors(state);
    portable_detail::ValueSize bytes(limits.payload_bytes); write_state(bytes,state); return bytes.size();
}
std::string encode_portable_scene_state(const PortableSceneState& state, PortableSceneLimits limits) {
    portable_detail::ValueWriter writer(portable_scene_payload_bytes(state,limits)); write_state(writer,state);
    return std::move(writer).finish();
}
PortableSceneState decode_portable_scene_state(std::string_view payload, PortableSceneLimits limits) {
    limits_valid(limits);
    if (payload.size() > limits.payload_bytes) throw std::length_error("portable scene wire payload budget exceeded");
    portable_detail::ValueReader scan(payload); (void)read_state(scan,limits,false);
    portable_detail::ValueReader read(payload); auto state = read_state(read,limits,true);
    (void)portable_scene_payload_bytes(state,limits); return state;
}
} // namespace selenis
