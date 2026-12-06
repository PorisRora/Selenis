// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/layer_shaders.hpp"
#include "selenis/hlsl_compiler.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace selenis {
void LayerShaderRegistry::validate_properties(const LayerShaderBinding& binding) const {
    require_owner();
    validate_binding(binding);
}
namespace {
struct MutationScope {
    bool& active;
    explicit MutationScope(bool& value) : active(value) {
        if (active) throw std::logic_error("layer shader operation is not reentrant");
        active = true;
    }
    ~MutationScope() { active = false; }
};

bool space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool letter(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}
void name(std::string_view value, std::size_t limit, bool allow_empty = false) {
    if ((!allow_empty && value.empty()) || value.size() > limit
        || std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        throw std::invalid_argument("layer shader name outside byte bounds");
}
void uniform_name(std::string_view value, std::size_t limit) {
    name(value, limit);
    if (!letter(value.front()) || !std::all_of(value.begin() + 1, value.end(),
            [](char c) { return letter(c) || digit(c); }))
        throw std::invalid_argument("layer shader uniform requires an ASCII identifier");
    if (value == "id" || value == "shader" || value == "shaderconstant" || value == "shadertexture")
        throw std::invalid_argument("layer shader uniform conflicts with a command field");
}

std::vector<std::string> names(std::string_view text, std::size_t count, std::size_t bytes) {
    std::vector<std::string> result;
    if (text.empty()) return result;
    while (true) {
        const auto end = text.find(',');
        const auto field = trim(text.substr(0, end));
        uniform_name(field, bytes);
        if (result.size() == count) throw std::length_error("layer shader property list exceeds budget");
        // The native property producer appends every token in list order.
        result.emplace_back(field);
        if (end == text.npos) return result;
        text.remove_prefix(end + 1);
    }
}

float scalar(std::string_view text) {
    text = trim(text);
    if (text.empty() || text.size() > 128) throw std::invalid_argument("invalid layer shader scalar length");
    std::size_t i = 0;
    if (text[i] == '+' || text[i] == '-') ++i;
    bool has_digit = false;
    while (i < text.size() && digit(text[i])) { ++i; has_digit = true; }
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && digit(text[i])) { ++i; has_digit = true; }
    }
    if (!has_digit) throw std::invalid_argument("layer shader scalar requires decimal digits");
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        const auto begin = i;
        while (i < text.size() && digit(text[i])) ++i;
        if (i == begin) throw std::invalid_argument("invalid layer shader scalar exponent");
    }
    if (i != text.size()) throw std::invalid_argument("trailing layer shader scalar bytes");
    if (text.front() == '+') text.remove_prefix(1);
    float value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(value))
        throw std::invalid_argument("layer shader scalar outside finite float range");
    return value;
}
std::vector<float> values(std::string_view text, std::size_t count) {
    std::vector<float> result;
    while (true) {
        const auto end = text.find(',');
        if (result.size() == count) throw std::length_error("layer shader float array exceeds budget");
        result.push_back(scalar(text.substr(0, end)));
        if (end == text.npos) return result;
        text.remove_prefix(end + 1);
    }
}
const std::string& required(const ScriptTag& tag, std::string_view field) {
    const auto found = tag.parameters.find(std::string(field));
    if (found == tag.parameters.end()) throw std::invalid_argument("layer shader missing field: " + std::string(field));
    return found->second;
}
LayerShaderLimits checked(LayerShaderLimits limits) {
    if (!limits.max_programs || limits.max_programs > 4096
        || !limits.max_source_bytes || limits.max_source_bytes > maximum_script_bytes
        || !limits.max_total_source_bytes || limits.max_total_source_bytes > 64 * 1024 * 1024
        || !limits.max_name_bytes || limits.max_name_bytes > 1024
        || !limits.max_constants || limits.max_constants > 256
        || !limits.max_values_per_constant || limits.max_values_per_constant > 4096
        || !limits.max_total_constant_values || limits.max_total_constant_values > 16384
        || !limits.max_textures || limits.max_textures > 32
        || !limits.max_texture_rgba_bytes || limits.max_texture_rgba_bytes > 64 * 1024 * 1024)
        throw std::invalid_argument("layer shader limits outside project bounds");
    return limits;
}
std::string suffix(std::string_view file) {
    const auto dot = file.find_last_of('.');
    if (dot == file.npos) return {};
    std::string result(file.substr(dot));
    for (char& c : result) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return result;
}
void validate_parameters(const std::vector<LayerShaderConstant>& constants,
    const std::vector<LayerShaderTexture>& textures, const LayerShaderLimits& limits) {
    if (constants.size() > limits.max_constants || textures.size() > limits.max_textures)
        throw std::length_error("layer shader binding exceeds property budget");
    std::set<std::string, std::less<>> constant_names;
    std::size_t total_values = 0, total_pixels = 0;
    std::set<const RgbaImage*> images;
    for (const auto& constant : constants) {
        uniform_name(constant.name, limits.max_name_bytes);
        constant_names.insert(constant.name);
        if (constant.values.empty() || constant.values.size() > limits.max_values_per_constant
            || constant.values.size() > limits.max_total_constant_values - total_values)
            throw std::length_error("layer shader binding exceeds float budget");
        total_values += constant.values.size();
        if (!std::all_of(constant.values.begin(), constant.values.end(), [](float v) { return std::isfinite(v); }))
            throw std::invalid_argument("layer shader binding contains a nonfinite float");
    }
    for (const auto& texture : textures) {
        uniform_name(texture.name, limits.max_name_bytes);
        if (constant_names.count(texture.name))
            throw std::invalid_argument("layer shader scalar/sampler binding name collision");
        name(texture.resource, limits.max_name_bytes);
        if (!texture.image) throw std::runtime_error("layer shader sampler has no image: " + texture.name);
        const auto& image = *texture.image;
        if (!image.width || !image.height || image.width > limits.max_texture_rgba_bytes / 4 / image.height)
            throw std::length_error("layer shader texture dimensions exceed RGBA budget");
        const auto bytes = std::size_t(image.width) * image.height * 4;
        if (image.pixels.size() != bytes) throw std::invalid_argument("layer shader texture has invalid RGBA length");
        if (images.insert(texture.image.get()).second) {
            if (image.pixels.capacity() > limits.max_texture_rgba_bytes - total_pixels)
                throw std::length_error("layer shader textures exceed combined RGBA capacity budget");
            total_pixels += image.pixels.capacity();
        }
    }
}
} // namespace

LayerShaderLanguage layer_shader_language(std::string_view resource) {
    const auto extension = suffix(resource);
    if (extension == ".hlsl") return LayerShaderLanguage::hlsl;
    if (extension == ".fx" || extension == ".cso" || extension == ".fxo")
        throw std::invalid_argument("layer shader compiled/effects resource extension is unsupported");
    return LayerShaderLanguage::glsl_es;
}

void validate_layer_shader_draw_binding(const LayerShaderDrawBinding& binding, LayerShaderLimits limits) {
    limits = checked(limits);
    if (!binding.program || !binding.program->backend)
        throw std::invalid_argument("layer shader draw requires an owning compiled program");
    const auto& source = binding.program->source;
    name(source.id, limits.max_name_bytes);
    name(source.resource, limits.max_name_bytes);
    if (resource_key(source.resource) != source.resource || layer_shader_language(source.resource) != source.language)
        throw std::invalid_argument("layer shader draw requires a canonical mounted fragment resource");
    if (binding.program->backend->source_language() != source.language)
        throw std::invalid_argument("layer shader executable source language differs from its descriptor");
    if (source.language == LayerShaderLanguage::hlsl && !hlsl_compiler_available())
        throw std::invalid_argument("layer shader HLSL compiler is unavailable in this build");
    if (!source.generation) throw std::invalid_argument("layer shader draw requires a published generation");
    if (source.fragment.empty() || source.fragment.find('\0') != source.fragment.npos)
        throw std::invalid_argument("layer shader draw requires nonempty NUL-free fragment source");
    if (source.fragment.size() > limits.max_source_bytes || source.fragment.size() > limits.max_total_source_bytes)
        throw std::length_error("layer shader draw source exceeds byte budget");
    validate_parameters(binding.constants, binding.textures, limits);
}
void validate_layer_shader_binding_metadata(const LayerShaderBinding& binding, LayerShaderLimits limits) {
    limits = checked(limits);
    name(binding.shader, limits.max_name_bytes, true);
    validate_parameters(binding.constants, binding.textures, limits);
}

LayerShaderRegistry::LayerShaderRegistry(std::shared_ptr<const Resources> resources,
    LayerShaderCompiler compiler, LayerShaderPathResolver resolver, LayerShaderLimits limits)
    : resources_(std::move(resources)), compiler_(std::move(compiler)),
      resolver_(std::move(resolver)), limits_(checked(limits)) {}

void LayerShaderRegistry::require_owner() const {
    if (owner_ != std::this_thread::get_id())
        throw std::logic_error("layer shader registry requires its owner thread");
}
std::size_t LayerShaderRegistry::size() const { require_owner(); return programs_.size(); }
std::size_t LayerShaderRegistry::source_bytes() const { require_owner(); return source_bytes_; }
std::shared_ptr<const LayerShaderProgram> LayerShaderRegistry::find(std::string_view id) const {
    require_owner();
    name(id, limits_.max_name_bytes);
    const auto found = programs_.find(id);
    return found == programs_.end() ? nullptr : found->second;
}
void LayerShaderRegistry::clear() {
    require_owner();
    MutationScope scope(mutating_);
    programs_.clear();
    source_bytes_ = 0;
}
void LayerShaderRegistry::copy_programs_from(const LayerShaderRegistry& other) {
    require_owner(); other.require_owner();
    programs_ = other.programs_;
    source_bytes_ = other.source_bytes_;
    generation_ = other.generation_;
}
void LayerShaderRegistry::swap_programs(LayerShaderRegistry& other) noexcept {
    static_assert(std::is_nothrow_swappable_v<decltype(programs_)>);
    programs_.swap(other.programs_);
    std::swap(source_bytes_, other.source_bytes_);
    std::swap(generation_, other.generation_);
}

std::shared_ptr<const LayerShaderProgram> LayerShaderRegistry::apply(const ScriptTag& tag,
    const std::function<void(std::string_view)>& on_failure) {
    require_owner();
    MutationScope scope(mutating_);
    if (tag.name != "lyshader") throw std::invalid_argument("layer shader registration requires lyshader");
    validate_tag(tag);
    for (const auto& field : tag.parameters) {
        if (field.first != "id" && field.first != "file" && !event_routing_field(tag, field.first))
            { if (!command_log_and_return) throw std::invalid_argument("unsupported lyshader field: " + field.first); }
    }
    const auto file_field = tag.parameters.find("file");
    if (on_failure && (file_field == tag.parameters.end() || file_field->second.empty())) {
        on_failure("lyshader: no shader file was specified");
        return {};
    }
    const std::string id = required(tag, "id");
    const std::string file = required(tag, "file");
    name(id, limits_.max_name_bytes);
    name(file, limits_.max_name_bytes);
    const auto key = resource_key(resolver_ ? resolver_(file) : file);
    const auto language = layer_shader_language(key);
    if (language == LayerShaderLanguage::hlsl && !hlsl_compiler_available())
        throw std::invalid_argument("lyshader HLSL compiler is unavailable: " + key);
    if (!resources_) throw std::runtime_error("lyshader requires mounted Resources");
    const auto prior = programs_.find(id);
    if (prior == programs_.end() && programs_.size() == limits_.max_programs)
        throw std::length_error("layer shader registry exceeds program budget");
    auto bytes = resources_->read(key);
    if (!bytes || bytes->empty()) {
        const auto message = (bytes ? "lyshader resource is empty: " : "lyshader resource is missing: ") + key;
        if (on_failure) { on_failure(message); return {}; }
        if (!bytes) throw std::runtime_error(message);
        throw std::invalid_argument(message);
    }
    if (!compiler_) throw std::runtime_error("lyshader requires an actual shader compiler");
    if (bytes->find('\0') != bytes->npos)
        throw std::invalid_argument("lyshader source contains NUL: " + key);
    if (bytes->size() > limits_.max_source_bytes) throw std::length_error("layer shader source exceeds budget");
    const auto retained_bytes = source_bytes_ - (prior == programs_.end() ? 0 : prior->second->source.fragment.size());
    if (retained_bytes > limits_.max_total_source_bytes
        || bytes->size() > limits_.max_total_source_bytes - retained_bytes)
        throw std::length_error("layer shader registry exceeds source byte budget");
    if (generation_ == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("layer shader generation exhausted");
    auto candidate = std::make_shared<LayerShaderProgram>();
    candidate->source = {id, key, std::move(*bytes), generation_ + 1, language};
    try {
        candidate->backend = compiler_(candidate->source);
        if (!candidate->backend) throw std::runtime_error("lyshader compiler returned no executable: " + key);
    } catch (const std::runtime_error& error) {
        if (!on_failure) throw;
        on_failure(error.what());
        return {};
    } catch (const std::invalid_argument& error) {
        if (!on_failure) throw;
        on_failure(error.what());
        return {};
    }
    if (candidate->backend->source_language() != language)
        throw std::invalid_argument("lyshader compiler does not support the resource language: " + key);
    const auto total = retained_bytes + candidate->source.fragment.size();
    if (prior == programs_.end()) programs_.emplace(id, candidate);
    else prior->second = candidate;
    source_bytes_ = total;
    generation_ = candidate->source.generation;
    return candidate;
}

void LayerShaderRegistry::validate_binding(const LayerShaderBinding& binding) const {
    validate_layer_shader_binding_metadata(binding, limits_);
}

LayerShaderPropertyUpdate LayerShaderRegistry::prepare_properties(const ScriptTag& tag,
    const LayerShaderBinding& retained, LayerShaderTextureReader reader) const {
    require_owner();
    MutationScope scope(mutating_);
    if (tag.name != "lyprop") throw std::invalid_argument("layer shader properties require lyprop");
    validate_tag(tag);
    const ScriptTag input = tag;
    validate_binding(retained);
    LayerShaderPropertyUpdate update{retained, {}};
    const auto shader = input.parameters.find("shader");
    if (shader != input.parameters.end()) {
        name(shader->second, limits_.max_name_bytes, true);
        update.binding.shader = shader->second;
        update.consumed_fields.emplace_back("shader");
    }
    // Assignment stores a name. Program resolution belongs to prepare_draw,
    // so a layer can name a shader before its resource is registered.
    const auto constants = input.parameters.find("shaderconstant");
    if (constants != input.parameters.end()) {
        auto fields = names(constants->second, limits_.max_constants, limits_.max_name_bytes);
        std::vector<LayerShaderConstant> candidate;
        std::size_t total = 0;
        for (const auto& field : fields) {
            auto data = values(required(input, field), limits_.max_values_per_constant);
            if (data.size() > limits_.max_total_constant_values - total)
                throw std::length_error("layer shader constants exceed combined float budget");
            total += data.size();
            candidate.push_back({field, std::move(data)});
        }
        update.binding.constants = std::move(candidate);
        update.consumed_fields.emplace_back("shaderconstant");
        update.consumed_fields.insert(update.consumed_fields.end(), fields.begin(), fields.end());
    }
    const auto textures = input.parameters.find("shadertexture");
    if (textures != input.parameters.end()) {
        auto fields = names(textures->second, limits_.max_textures, limits_.max_name_bytes);
        std::vector<LayerShaderTexture> candidate;
        for (const auto& field : fields) {
            const auto attribute = input.parameters.find(field);
            if (command_log_and_return && (attribute == input.parameters.end() || attribute->second.empty())) continue;
            const auto& file = required(input, field);
            name(file, limits_.max_name_bytes);
            // Validation permits mounted aliases here; the explicit image reader
            // resolves them through the same current resource provider as lyc.
            if (!reader) throw std::runtime_error("layer shader textures require a mounted image reader");
            auto image = reader(file);
            if (!image && command_log_and_return) continue; // Native only appends an acquired Surface.
            if (!image) throw std::runtime_error("layer shader texture resource is missing: " + file);
            candidate.push_back({field, file, std::move(image)});
        }
        update.binding.textures = std::move(candidate);
        update.consumed_fields.emplace_back("shadertexture");
        update.consumed_fields.insert(update.consumed_fields.end(), fields.begin(), fields.end());
    }
    validate_binding(update.binding);
    return update;
}

LayerShaderDrawBinding LayerShaderRegistry::prepare_draw(const LayerShaderBinding& binding) const {
    require_owner();
    validate_binding(binding);
    if (binding.shader.empty()) return {};
    auto program = find(binding.shader);
    if (!program) throw std::runtime_error("layer shader draw program is not registered: " + binding.shader);
    LayerShaderDrawBinding draw{std::move(program), binding.constants, binding.textures};
    validate_layer_shader_draw_binding(draw, limits_);
    return draw;
}
std::shared_ptr<const LayerShaderDrawBinding> LayerShaderRegistry::prepare_retained_draw(
        const LayerShaderBinding& binding) const {
    auto draw = std::make_shared<LayerShaderDrawBinding>(prepare_draw(binding));
    draw->immutable_self = draw;
    return draw;
}
} // namespace selenis
