// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/layer_commands.hpp"
#include "selenis/surface_source_owner.hpp"
#include "selenis/layer_tree.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
// This guard also rejects mutation from a caller-supplied PNG provider.
class Mutation {
public:
    explicit Mutation(bool& active) : active_(active) {
        if (active_) throw std::logic_error("layer command mutation is not reentrant");
        active_ = true;
    }
    ~Mutation() { active_ = false; }
private:
    bool& active_;
};
void decimal_name(std::string_view name) {
    if (name.empty() || name.size() > 10 || (name.size() > 1 && name.front() == '0'))
        throw std::invalid_argument("layer name requires canonical decimal 0..INT32_MAX");
    std::uint64_t value = 0;
    for (auto c : name) {
        if (c < '0' || c > '9') throw std::invalid_argument("hierarchical/nondecimal layer names unsupported");
        value = value * 10 + static_cast<unsigned>(c - '0');
        if (value > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
            throw std::invalid_argument("layer name exceeds INT32_MAX");
    }
}
const std::string& required(const ScriptTag& tag, const char* field) {
    const auto found = tag.parameters.find(field);
    if (found == tag.parameters.end()) throw std::invalid_argument(std::string("layer command requires ") + field);
    return found->second;
}
double number(std::string_view text) {
    if (command_log_and_return) return command_atof(text);
    // Strict locale-independent subset of native atof: decimal, optional sign,
    // optional dot/exponent. No whitespace, prefix acceptance, NaN or infinity.
    if (text.empty()) throw std::invalid_argument("empty layer number");
    std::size_t i = 0;
    if (text[i] == '+' || text[i] == '-') ++i;
    bool digits = false;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') { ++i; digits = true; }
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') { ++i; digits = true; }
    }
    if (!digits) throw std::invalid_argument("invalid layer decimal");
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        const auto start = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
        if (start == i) throw std::invalid_argument("invalid layer exponent");
    }
    if (i != text.size()) throw std::invalid_argument("trailing layer number bytes");
    if (text.front() == '+') text.remove_prefix(1);
    double value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(value))
        throw std::invalid_argument("layer number outside finite representable range");
    return value;
}
double native_scalar(std::string_view text) {
    const auto value = number(text);
    if (std::abs(value) > 1e6) throw std::invalid_argument("layer coordinate exceeds project budget");
    return static_cast<double>(static_cast<float>(value));
}
Color rgb(std::string_view text, double alpha) {
    // Native SetProperty uses base-16 strtoul. Keep the supported RGB24
    // domain and full-input validation while accepting its hex prefix.
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text.remove_prefix(2);
    if (text.empty() || text.size() > 6)
        throw std::invalid_argument("colormultiply requires one to six hex digits with optional 0x prefix");
    std::uint32_t value = 0;
    for (auto c : text) {
        unsigned digit;
        if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A') + 10;
        else throw std::invalid_argument("invalid colormultiply hex digit");
        value = value * 16 + digit;
    }
    return {double((value >> 16) & 255) / 255, double((value >> 8) & 255) / 255, double(value & 255) / 255, alpha};
}
FloatRect clip_rectangle(std::string_view text, bool allow_empty = false) {
    std::array<double, 4> fields{};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto comma = text.find(',');
        if ((i < 3 && comma == text.npos) || (i == 3 && comma != text.npos))
            throw std::invalid_argument("clip requires four comma-separated finite numbers");
        const auto field = text.substr(0, comma);
        if (field.empty()) throw std::invalid_argument("empty clip component");
        fields[i]=native_scalar(field);
        if (comma != text.npos) text.remove_prefix(comma + 1);
    }
    if (fields[2] < 0 || fields[3] < 0 || (!allow_empty && (!fields[2] || !fields[3])))
        throw std::invalid_argument(allow_empty ? "group clip requires nonnegative width and height"
                                               : "clip requires positive width and height");
    return {fields[0], fields[1], fields[2], fields[3]};
}
bool integral_rectangle(FloatRect r) noexcept {
    for (const auto value : {r.x,r.y,r.width,r.height}) if (value!=std::trunc(value)) return false;
    return true;
}
void known_fields(const ScriptTag& tag) {
    if (command_log_and_return) return;
    for (const auto& field : tag.parameters)
        if (field.first != "id" && field.first != "left" && field.first != "top"
            && field.first != "alpha" && field.first != "visible" && field.first != "colormultiply"
            && field.first != "clip" && field.first != "intermediate_render"
            && field.first != "intermediate_render_mask"
            && field.first != "layermode" && field.first != "negative" && field.first != "grayscale"
            && !event_routing_field(tag, field.first))
            { if (!command_log_and_return) throw std::invalid_argument("unsupported lyprop field: " + field.first); }
    if (std::none_of(tag.parameters.begin(), tag.parameters.end(), [&](const auto& field) {
            return field.first != "id" && !event_routing_field(tag, field.first);
        })) throw std::invalid_argument("lyprop requires an actual property update");
}
} // namespace

void assign_layer_transform(SceneNode& node,const LayerTransformState& transform) {
    const auto matrix=compose_layer_transform(transform);
    node.properties.transform=matrix;
    node.properties.transform_active=layer_transform_active(transform);
}

void assign_layer_clip(SceneNode& node,FloatRect r,bool numeric_hierarchy) {
    for (auto* value : {&r.x,&r.y,&r.width,&r.height}) {
        if (!std::isfinite(*value) || std::abs(*value)>1000000)
            throw std::invalid_argument("layer clip exceeds finite coordinate budget");
        *value=static_cast<float>(*value);
    }
    if (r.width<0 || r.height<0) throw std::invalid_argument("layer clip requires nonnegative extents");
    if (numeric_hierarchy && node.kind==SceneNodeKind::group) {
        node.intermediate.local_extent.reset(); node.intermediate.local_rectangle.reset();
        if (integral_rectangle(r)) node.intermediate.local_extent=PixelRect{int(r.x),int(r.y),int(r.width),int(r.height)};
        else node.intermediate.local_rectangle=r;
        return;
    }
    if (node.kind!=SceneNodeKind::image || (!node.image&&!node.source_owner) || !r.width || !r.height)
        throw std::invalid_argument("image clip requires an owned image and positive extents");
    const auto width=node.source_owner?node.source_owner->width():node.image->width;
    const auto height=node.source_owner?node.source_owner->height():node.image->height;
    if (!integral_rectangle(r)) {
        if (!numeric_hierarchy) throw std::invalid_argument("flat-root clip requires integral components");
        auto actual=intersect_rectangles(r,{0,0,double(width),double(height)});
        if (!actual.width || !actual.height) actual={0,0,0,0};
        node.requested_source.reset(); node.source.reset();
        node.requested_source_rectangle=r; node.source_rectangle=actual;
        node.bounds={0,0,actual.width,actual.height};
    } else {
        const PixelRect requested{int(r.x),int(r.y),int(r.width),int(r.height)};
        auto actual=intersect_pixels(requested,{0,0,int(width),int(height)});
        if (!actual.width||!actual.height) actual={0,0,0,0};
        node.requested_source_rectangle.reset(); node.source_rectangle.reset();
        node.requested_source=requested; node.source=actual;
        node.bounds={numeric_hierarchy ? 0.0 : double(actual.x),numeric_hierarchy ? 0.0 : double(actual.y),
            double(actual.width),double(actual.height)};
    }
}

LayerLogicalGeometry layer_logical_geometry(const SceneNode& node,const LayerTransformState& transform) noexcept {
    const auto bounds=node.logical_bounds();
    const float left=static_cast<float>(transform.position.x),top=static_cast<float>(transform.position.y);
    return {left,top,node.logical_right(left),node.logical_bottom(top),float(bounds.width),float(bounds.height)};
}

LayerDirectPropertyCandidate prepare_layer_direct_properties(SceneNode node,
    LayerTransformState transform,LayerShaderBinding shader,
    const LayerDirectPropertyUpdate& update,const LayerShaderRegistry& shaders) {
    const auto write=[](const std::optional<float>& value,auto& field) {
        if (!value) return;
        if (!std::isfinite(*value) || std::abs(*value)>1000000)
            throw std::invalid_argument("direct layer scalar exceeds finite coordinate budget");
        field=*value;
    };
    write(update.left,transform.position.x); write(update.top,transform.position.y);
    write(update.anchor_x,transform.anchor.x); write(update.anchor_y,transform.anchor.y);
    write(update.scale_x,transform.scale.x); write(update.scale_y,transform.scale.y);
    if (update.rotate) transform.rotation_degrees=normalize_layer_rotation(*update.rotate);
    if (update.reverse_x) transform.reverse_x=*update.reverse_x;
    if (update.reverse_y) transform.reverse_y=*update.reverse_y;
    assign_layer_transform(node,transform);
    write(update.alpha,node.properties.opacity);
    if (update.visible) node.properties.visible=*update.visible;
    if (update.clip) assign_layer_clip(node,*update.clip);
    if (update.mode) node.style.mode=*update.mode;
    if (update.color_key) node.style.color_key=*update.color_key;
    if (update.color_multiply) {
        const auto color=*update.color_multiply;
        if (color>0xffffffU) throw std::invalid_argument("direct RGB multiply exceeds low24 domain");
        node.properties.tint.r=double((color>>16)&255)/255;
        node.properties.tint.g=double((color>>8)&255)/255;
        node.properties.tint.b=double(color&255)/255;
    }
    if (update.negative) node.style.negative=*update.negative;
    if (update.grayscale) node.style.grayscale=*update.grayscale;
    if (update.mask_transition) {
        node.style.mask_vague=update.mask_transition->first;
        node.style.mask_step=update.mask_transition->second;
    }
    validate_layer_render_style(node.style);
    const bool shader_changed=update.shader || update.shader_constants || update.shader_textures;
    if (update.shader) shader.shader=*update.shader;
    if (update.shader_constants) shader.constants=*update.shader_constants;
    if (update.shader_textures) shader.textures=*update.shader_textures;
    if (shader_changed) {
        shaders.validate_properties(shader);
        node.shader=shaders.find(shader.shader)
            ? shaders.prepare_retained_draw(shader) : nullptr;
    }
    return {std::move(node),std::move(transform),std::move(shader)};
}

LayerIntermediateMode parse_layer_intermediate_mode(
    SceneIntermediateRender retained, std::optional<std::string_view> mode) {
    LayerIntermediateMode result{std::move(retained), LayerIntermediateCase::absent};
    if (!mode) return result;
    if (mode->find('\0') != mode->npos)
        throw std::invalid_argument("NUL in intermediate_render is outside the ingress subset");
    if (*mode == "0") {
        result.state.enabled = false;
        result.action = LayerIntermediateCase::disable;
    } else {
        result.state.enabled = true;
        if (*mode == "2") {
            result.state.raw_format = 1;
            result.action = LayerIntermediateCase::raw1;
        } else if (*mode == "1") {
            result.state.raw_format = 2;
            result.action = LayerIntermediateCase::raw2;
        } else result.action = LayerIntermediateCase::retained_format_enable;
    }
    return result;
}

LayerCommands::LayerCommands(Scene& scene, PngReader reader, ImageLimits limits, bool numeric_hierarchy,
                             LayerMaskReader mask_reader)
    : scene_(scene), reader_(std::move(reader)), mask_reader_(std::move(mask_reader)),
      image_limits_(limits), numeric_hierarchy_(numeric_hierarchy) {}

SceneNode LayerCommands::ordinary_leaf(SceneNodeId id) const {
    auto node = scene_.node(id);
    const auto& transform = node.properties.transform;
    if ((!numeric_hierarchy_ && (node.kind == SceneNodeKind::group
            || scene_.parent(id) != scene_root || !scene_.children(id).empty()))
        || (!numeric_hierarchy_ && (transform.a != 1 || transform.b != 0 || transform.c != 0
            || transform.d != 1 || node.properties.tint.a != 1))
        || (node.properties.clip && (!numeric_hierarchy_ || node.kind != SceneNodeKind::group)))
        throw std::invalid_argument("layer commands require an ordinary untranslated-basis root leaf");
    if (node.source_rectangle) {
        const auto r=*node.source_rectangle;
        if (node.kind!=SceneNodeKind::image || !numeric_hierarchy_ || node.bounds.x!=0 || node.bounds.y!=0
            || node.bounds.width!=r.width || node.bounds.height!=r.height)
            throw std::invalid_argument("existing float crop geometry is outside layer command subset");
    } else if (node.source) {
        if (node.kind != SceneNodeKind::image
            || node.bounds.x != (numeric_hierarchy_ ? 0 : node.source->x)
            || node.bounds.y != (numeric_hierarchy_ ? 0 : node.source->y)
            || node.bounds.width != node.source->width || node.bounds.height != node.source->height)
            throw std::invalid_argument("existing image crop geometry is outside layer command subset");
    } else {
        if (node.bounds.x != 0 || node.bounds.y != 0)
            throw std::invalid_argument("existing drawable geometry is outside layer command subset");
        if (node.kind == SceneNodeKind::image) {
            if (!node.source_owner && !node.image)
                throw std::invalid_argument("existing image has no owned surface");
            const auto width = node.source_owner ? node.source_owner->width() : node.image->width;
            const auto height = node.source_owner ? node.source_owner->height() : node.image->height;
            if (node.bounds.width != width || node.bounds.height != height)
                throw std::invalid_argument("existing drawable geometry is outside layer command subset");
        }
    }
    return node;
}
void LayerCommands::require_free_binding(std::string_view name, SceneNodeId id) const {
    if (numeric_hierarchy_) (void)LayerPath::parse(name);
    else decimal_name(name);
    if (id == scene_root || bindings_.find(name) != bindings_.end())
        throw std::invalid_argument("zero scene ID or duplicate layer name");
    for (const auto& entry : bindings_)
        if (entry.second == id) throw std::invalid_argument("scene node already has a layer name");
}
void LayerCommands::bind(std::string name, SceneNodeId id) {
    Mutation guard(mutating_);
    require_free_binding(name, id);
    (void)ordinary_leaf(id);
    bindings_.emplace(std::move(name), id);
}
void LayerCommands::create_image(std::string name, SceneNodeId id, std::string_view file) {
    Mutation guard(mutating_);
    require_free_binding(name, id);
    if (scene_.contains(id)) throw std::invalid_argument("project image creation cannot replace an existing node");
    if (!reader_) throw std::logic_error("project image creation requires a PNG reader");
    if (file.empty() || file.size() > 1024 || file.find('\0') != file.npos)
        throw std::invalid_argument("invalid project PNG resource name");
    auto staged = bindings_;
    staged.emplace(std::move(name), id);
    const auto bytes = reader_(file);
    if (!bytes) throw std::runtime_error("PNG resource is missing");
    auto image = std::make_shared<RgbaImage>(decode_png_rgba(*bytes, image_limits_));
    SceneNode node;
    node.kind = SceneNodeKind::image;
    node.bounds = {0, 0, double(image->width), double(image->height)};
    node.image = std::move(image);
    node.surface_format=node.image->opaque_gray8_source ? 0u : 2u;
    node.sampling = Sampling::linear;
    scene_.create(id, std::move(node));
    bindings_.swap(staged);
}
void LayerCommands::unbind(std::string_view name) {
    Mutation guard(mutating_);
    if (numeric_hierarchy_) (void)LayerPath::parse(name);
    else decimal_name(name);
    const auto found = bindings_.find(name);
    if (found == bindings_.end()) throw std::invalid_argument("unknown layer name");
    bindings_.erase(found);
}
std::optional<SceneNodeId> LayerCommands::lookup(std::string_view name) const {
    const auto found = bindings_.find(name);
    if (found == bindings_.end()) return std::nullopt;
    return found->second;
}
bool LayerCommands::handles(std::string_view command) const noexcept { return command == "lyprop"; }
LayerPropertyOutcome LayerCommands::apply(const ScriptTag& tag) {
    Mutation guard(mutating_);
    auto node = prepare_if_present(tag);
    if (!node) return LayerPropertyOutcome::missing_target;
    const auto id = lookup(required(tag, "id"));
    scene_.update(*id, std::move(*node));
    return LayerPropertyOutcome::updated;
}
SceneNode LayerCommands::prepare(const ScriptTag& tag) const {
    auto node = prepare_if_present(tag);
    if (!node) throw std::invalid_argument("lyprop requires an explicitly bound existing layer");
    return std::move(*node);
}
std::optional<SceneNode> LayerCommands::prepare_if_present(const ScriptTag& tag) const {
    (void)validate_tag(tag);
    if (!handles(tag.name)) throw std::invalid_argument("unsupported layer command: " + tag.name);
    const auto& name = required(tag, "id");
    if (numeric_hierarchy_) (void)LayerPath::parse(name);
    else decimal_name(name);
    const auto id = lookup(name);
    if (!id || !scene_.contains(*id)) return std::nullopt;
    known_fields(tag);
    auto node = ordinary_leaf(*id);
    const auto mode = tag.parameters.find("intermediate_render");
    if (mode != tag.parameters.end()) {
        if (!numeric_hierarchy_ || node.kind != SceneNodeKind::group)
            throw std::invalid_argument("unsupported intermediate_render target: numeric-hierarchy group required");
        auto parsed = parse_layer_intermediate_mode(node.intermediate, mode->second);
        if (parsed.action == LayerIntermediateCase::retained_format_enable)
            throw std::invalid_argument("unsupported intermediate_render retained-format enable: only exact 1 and 2 have enabled consumers");
        node.intermediate = std::move(parsed.state);
    }
    const auto mask_field=tag.parameters.find("intermediate_render_mask");
    if (mask_field != tag.parameters.end()) {
        if (!mask_reader_) throw std::logic_error("ordinary mask resource reader is not configured");
        if (mask_field->second.find('\0') != mask_field->second.npos)
            throw std::invalid_argument("NUL in ordinary mask resource is unsupported");
        // This string is always a normal resource request, including empty and
        // "0". A present mask property neither enables a pass nor changes its format.
        auto loaded=mask_reader_(mask_field->second);
        switch (loaded.kind) {
        case OrdinaryMaskLoadKind::missing:
            if (loaded.mask) throw std::invalid_argument("missing mask resource retained unexpected pixels");
            if (node.kind == SceneNodeKind::group) node.intermediate.mask.reset();
            else node.ordinary_mask.reset();
            break;
        case OrdinaryMaskLoadKind::alpha8:
            if (!loaded.mask) throw std::invalid_argument("alpha mask resource has no owned pixels");
            {
                RenderLimits mask_limits;
                mask_limits.max_dimension=image_limits_.max_dimension;
                mask_limits.max_texture_bytes=image_limits_.max_rgba_bytes;
                validate_ordinary_mask_image(*loaded.mask,mask_limits);
            }
            if (node.kind == SceneNodeKind::group) node.intermediate.mask=std::move(loaded.mask);
            else if ((node.surface_format == 1 || node.surface_format == 2)
                && (node.kind == SceneNodeKind::image
                    ? node.image && node.image->width == loaded.mask->width && node.image->height == loaded.mask->height
                    : node.kind == SceneNodeKind::solid && node.bounds.width == loaded.mask->width
                        && node.bounds.height == loaded.mask->height))
                node.ordinary_mask=std::move(loaded.mask);
            break;
        case OrdinaryMaskLoadKind::other_format:
            if (node.kind == SceneNodeKind::group)
                throw std::invalid_argument("ordinary group mask requires supported grayscale format 0");
            // The leaf native setter preserves its previous mask on an illegal
            // non-null surface. No RGBA-to-gray conversion or clearing occurs.
            break;
        default:
            throw std::invalid_argument("unknown ordinary mask load result");
        }
    }
    for (const auto& field : tag.parameters) {
        if (field.first == "left" || field.first == "top") {
            const auto scalar = native_scalar(field.second);
            if (field.first == "left") node.properties.transform.tx = scalar;
            else node.properties.transform.ty = scalar;
        }
        else if (field.first == "alpha") {
            const auto value = number(field.second);
            if (std::abs(value)>1000000) throw std::invalid_argument("layer alpha exceeds finite scalar budget");
            if (!numeric_hierarchy_ && (value<0 || value>255))
                throw std::invalid_argument("flat-root layer alpha outside 0..255");
            node.properties.opacity = static_cast<double>(static_cast<float>(value) / 255.0f);
        } else if (field.first == "visible") {
            if (field.second.find('\0') != field.second.npos) throw std::invalid_argument("NUL in visible unsupported");
            node.properties.visible = field.second != "0";
        } else if (field.first == "colormultiply") {
            node.properties.tint = rgb(field.second, node.properties.tint.a);
        } else if (field.first == "layermode") {
            if (field.second == "normal") node.style.mode = LayerBlendMode::normal;
            else if (field.second == "add") node.style.mode = LayerBlendMode::additive;
            else if (field.second == "multiply") node.style.mode = LayerBlendMode::multiply;
            else if (field.second == "screen") node.style.mode = LayerBlendMode::screen;
            else if (!command_log_and_return) throw std::invalid_argument("unsupported ordinary layer mode");
        } else if (field.first == "negative" || field.first == "grayscale") {
            if (field.first=="negative") node.style.negative=field.second!="0";
            else node.style.grayscale=field.second!="0";
        } else if (field.first == "clip") {
            assign_layer_clip(node,clip_rectangle(field.second,numeric_hierarchy_ && node.kind==SceneNodeKind::group),numeric_hierarchy_);
        }
    }
    if (node.intermediate.enabled) {
        if (node.intermediate.raw_format != 1 && node.intermediate.raw_format != 2)
            throw std::invalid_argument("enabled group requires raw format 1 or 2");
    }
    return node;
}
} // namespace selenis
