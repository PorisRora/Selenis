#include "window_output_access.hpp"
// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/gles_renderer.hpp"
#include "selenis/serica_feature.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/surface_source_owner.hpp"
#include "selenis/layer_shaders.hpp"
#include "selenis/hlsl_compiler.hpp"
#if SELENIS_HAS_SERICA
#include "serica/gles_context.hpp"
#ifdef __ANDROID__
#include "serica_api.hpp"
#endif
#include "serica/psb_render_limits.hpp"
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef _WIN32
#include <EGL/eglext_angle.h>
#endif
#include <GLES2/gl2.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstddef>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace selenis {
namespace {
[[noreturn]] void egl_error(const char* operation, EGLint error) {
    std::ostringstream message;
    message << operation << " failed (EGL 0x" << std::hex << error << ')';
    if (error == EGL_CONTEXT_LOST) throw GlesContextLost(message.str());
    throw std::runtime_error(message.str());
}
[[noreturn]] void egl_error(const char* operation) {
    egl_error(operation, eglGetError());
}
// KHR_robustness reports this value through the GLES2 API as well.
constexpr GLenum gl_context_lost = 0x0507;
void gl_check(const char* operation) {
    const auto error = glGetError();
    if (error == GL_NO_ERROR) return;
    std::ostringstream message;
    message << operation << " failed (GL 0x" << std::hex << error << ')';
    if (error == gl_context_lost) throw GlesContextLost(message.str());
    throw std::runtime_error(message.str());
}
#if !defined(__ANDROID__)
bool extension(const char* list, std::string_view name) {
    if (!list) return false;
    std::string_view text(list);
    while (!text.empty()) {
        const auto space = text.find(' ');
        if (text.substr(0, space) == name) return true;
        if (space == text.npos) break;
        text.remove_prefix(space + 1);
    }
    return false;
}
#endif
struct Binding {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface draw = EGL_NO_SURFACE, read = EGL_NO_SURFACE;
    static Binding current() noexcept {
        return {eglGetCurrentDisplay(), eglGetCurrentContext(),
                eglGetCurrentSurface(EGL_DRAW), eglGetCurrentSurface(EGL_READ)};
    }
};

// GLES and other client APIs can have different current bindings on one thread.
class CurrentScope {
    EGLenum api_;
    Binding caller_, es_;
    EGLDisplay display_;
    EGLint restore_error_ = EGL_SUCCESS;
    bool restored_ = false;
    bool noop_ = false;
public:
    explicit CurrentScope(EGLDisplay display) : api_(eglQueryAPI()),
        caller_(Binding::current()), display_(display) {
        if (api_ != EGL_OPENGL_ES_API) {
            if (!eglBindAPI(EGL_OPENGL_ES_API)) egl_error("eglBindAPI(GLES)");
            es_ = Binding::current();
            if (!eglBindAPI(api_)) egl_error("eglBindAPI(caller)");
        } else es_ = caller_;
    }
    ~CurrentScope() noexcept { if (!restored_) restore(); }
    CurrentScope(const CurrentScope&) = delete;
    CurrentScope& operator=(const CurrentScope&) = delete;
    void bind(EGLSurface surface, EGLContext context, bool force = false) {
        if (!force && api_ == EGL_OPENGL_ES_API && es_.display == display_
            && es_.context == context && es_.draw == surface && es_.read == surface) {
            noop_ = true;
            return;
        }
        noop_ = false;
        if (!eglBindAPI(EGL_OPENGL_ES_API)) egl_error("eglBindAPI(GLES)");
        if (!eglMakeCurrent(display_, surface, surface, context)) egl_error("eglMakeCurrent(renderer)");
    }
    bool restore() noexcept {
        if (noop_) {
            restored_ = true;
            return true;
        }
        const auto record = [this](EGLBoolean result) noexcept {
            if (result == EGL_TRUE) return true;
            const auto error = eglGetError();
            if (restore_error_ == EGL_SUCCESS || error == EGL_CONTEXT_LOST) restore_error_ = error;
            return false;
        };
        bool ok = record(eglBindAPI(EGL_OPENGL_ES_API));
        if (ok) {
            if (es_.context != EGL_NO_CONTEXT)
                ok = record(eglMakeCurrent(es_.display, es_.draw, es_.read, es_.context));
            else {
                const auto current = eglGetCurrentDisplay();
                if (current != EGL_NO_DISPLAY)
                    ok = record(eglMakeCurrent(current, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
            }
        }
        // Restore the caller's API even if its GLES context has been lost.
        if (api_ != EGL_OPENGL_ES_API && caller_.context != EGL_NO_CONTEXT) {
            if (!record(eglBindAPI(api_))) ok = false;
            else if (!record(eglMakeCurrent(caller_.display, caller_.draw, caller_.read, caller_.context))) ok = false;
        }
        if (!record(eglBindAPI(api_))) ok = false;
        restored_ = ok;
        return ok;
    }
    void finish() {
        if (!restore()) egl_error("restore caller EGL binding", restore_error_);
    }
    // Only teardown calls this, and only with no caller context in any API.
    void release_empty_thread() noexcept {
        if (!restored_ || caller_.context != EGL_NO_CONTEXT || es_.context != EGL_NO_CONTEXT) return;
        for (EGLenum api : {EGL_OPENGL_API, EGL_OPENVG_API}) {
            if (eglBindAPI(api)) {
                if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
                    eglBindAPI(api_);
                    return;
                }
            } else (void)eglGetError();
        }
        if (!eglReleaseThread()) { eglBindAPI(api_); return; }
        // EGL resets to GLES; retain a non-default caller selection if needed.
        if (api_ != EGL_OPENGL_ES_API) eglBindAPI(api_);
    }
};
struct ShaderRejected : std::runtime_error { using std::runtime_error::runtime_error; };
struct Shader {
    GLuint name = 0;
    ~Shader() noexcept { if (name) glDeleteShader(name); }
    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;
    Shader(GLenum kind, std::string_view source) {
        if (source.size() > static_cast<std::size_t>(std::numeric_limits<GLint>::max()))
            throw std::length_error("GL shader source exceeds length range");
        name = glCreateShader(kind);
        if (!name) { gl_check("glCreateShader"); throw std::runtime_error("GL returned shader zero"); }
        // A throwing constructor must explicitly release its own GL handle.
        try {
            const char* bytes = source.data();
            const auto length = static_cast<GLint>(source.size());
            glShaderSource(name, 1, &bytes, &length);
            glCompileShader(name);
            gl_check("compile renderer shader");
            GLint status = GL_FALSE;
            glGetShaderiv(name, GL_COMPILE_STATUS, &status);
            if (!status) {
                std::array<char, 2048> log{};
                glGetShaderInfoLog(name, static_cast<GLsizei>(log.size()), nullptr, log.data());
                throw ShaderRejected(std::string("renderer shader rejected: ") + log.data());
            }
        } catch (...) { glDeleteShader(name); name = 0; throw; }
    }
};
struct FrameObjects {
    std::vector<GLuint> textures, owned;
    explicit FrameObjects(std::size_t count) : textures(count,0) { owned.reserve(count); }
    void create(std::size_t index) {
        glGenTextures(1,&textures[index]);
        if (!textures[index]) throw std::runtime_error("GL returned temporary texture zero");
        owned.push_back(textures[index]);
    }
    void transfer_last() noexcept { owned.pop_back(); }
    ~FrameObjects() noexcept {
        if (!owned.empty()) glDeleteTextures(static_cast<GLsizei>(owned.size()),owned.data());
    }
};
void texture_parameters() {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
#include "gles_scene_cache.inc"

std::string gl_string(GLenum key) {
    const auto* text = glGetString(key);
    if (!text) { gl_check("glGetString"); throw std::runtime_error("missing renderer identity"); }
    return reinterpret_cast<const char*>(text);
}
constexpr const char* vertex_source = R"(
attribute vec2 position;
attribute vec2 texcoord;
#ifdef GL_FRAGMENT_PRECISION_HIGH
varying highp vec2 uv;
#else
varying mediump vec2 uv;
#endif
void main() { gl_Position = vec4(position, 0.0, 1.0); uv = texcoord; }
)";
constexpr const char* fragment_source = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
precision highp sampler2D;
#else
precision mediump float;
precision mediump sampler2D;
#endif
varying vec2 uv;
uniform sampler2D image;
uniform vec4 tint;
uniform bool textured;
uniform bool flip_image_y;
uniform bool rgbx_padding;
uniform sampler2D rule_mask;
uniform bool ruled;
uniform vec2 rule_params;
uniform sampler2D ordinary_mask;
uniform bool masked;
uniform vec2 ordinary_mask_params;
uniform int blend_mode;
uniform bool negative_color;
uniform bool grayscale_color;
uniform int target_format;
uniform sampler2D target_back;
uniform vec2 target_size;
void main() {
    vec4 source = vec4(1.0);
    if (textured) source = texture2D(image, vec2(uv.x, flip_image_y ? (1.0 - uv.y) : uv.y));
    if (target_format == 3) {
        vec4 bytes=floor(source*255.0+0.5);
        if (bytes.a==0.0) { gl_FragColor=vec4(0.0);return; }
        vec3 numerator=bytes.rgb*255.0+floor(bytes.a*0.5);
        vec3 quotient=floor(numerator/bytes.a);
        vec3 remainder=numerator-quotient*bytes.a;
        // Correct a driver reciprocal rounded one quotient to either side.
        quotient+=step(vec3(bytes.a),remainder)-(vec3(1.0)-step(vec3(0.0),remainder));
        gl_FragColor=vec4(min(quotient,vec3(255.0)),bytes.a)/255.0;
        return;
    }
    if (rgbx_padding) source.a = 1.0;
    if (masked) {
        float mask = texture2D(ordinary_mask, uv).a;
        float coverage = mask;
        if (ordinary_mask_params.x >= 0.0) {
            if (ordinary_mask_params.x == 0.0) coverage = step(mask, ordinary_mask_params.y);
            else coverage = clamp((ordinary_mask_params.y + ordinary_mask_params.x - mask)
                / (2.0 * ordinary_mask_params.x), 0.0, 1.0);
        }
        source.a *= coverage;
    }
    float alpha = source.a * tint.a;
    if (ruled) {
        float mask = texture2D(rule_mask, uv).a;
        alpha *= clamp((rule_params.y + rule_params.x - mask) / (2.0 * rule_params.x), 0.0, 1.0);
    }
    vec3 color = source.rgb;
    if (negative_color) color=vec3(1.0)-color;
    if (grayscale_color) color=vec3(dot(color,vec3(0.298912,0.586611,0.114478)));
    color *= tint.rgb;
    if (target_format == 2) {
        vec4 previous = texture2D(target_back, gl_FragCoord.xy / target_size);
        float kept = previous.a * (1.0 - alpha);
        float combined = kept + alpha;
        vec3 overlap = color;
        if (blend_mode == 1) overlap = min(previous.rgb + color, vec3(1.0));
        else if (blend_mode == 2) overlap = previous.rgb * color;
        else if (blend_mode == 4) overlap = previous.rgb + color - previous.rgb * color;
        vec3 weighted = previous.rgb * kept + color * alpha;
        if (blend_mode == 1 || blend_mode == 2 || blend_mode == 4)
            weighted = previous.rgb * kept + color * (alpha * (1.0 - previous.a))
                + overlap * (alpha * previous.a);
        vec3 rgb = combined > 0.0 ? weighted / combined : vec3(0.0);
        gl_FragColor = vec4(rgb, combined);
    }
    else if (target_format == 1) {
        if (blend_mode == 2) color = mix(vec3(1.0), color, alpha);
        else if (blend_mode == 4) color *= alpha;
        float stored_alpha = blend_mode == 2 ? 1.0 : blend_mode == 4 ? 0.0 : alpha;
        gl_FragColor = vec4(color, stored_alpha);
    }
    else if (blend_mode == 2) gl_FragColor = vec4(mix(vec3(1.0), color, alpha), 1.0);
    else if (blend_mode == 4) gl_FragColor = vec4(color * alpha, 0.0);
    else gl_FragColor = vec4(color * alpha, alpha);
}
)";

// Original vertex stage for the fixed layer ABI; resource fragments stay intact.
constexpr const char* layer_vertex_source = R"(
attribute vec4 position;
attribute vec2 coord0;
attribute vec2 coord1;
varying highp vec2 resultCoord0;
varying highp vec2 resultCoord1;
void main() {
    gl_Position = position;
    resultCoord0 = coord0;
    resultCoord1 = coord1;
}
)";
struct LayerProgramName {
    GLuint name = 0;
    ~LayerProgramName() noexcept { if (name) glDeleteProgram(name); }
};
struct LayerUniform {
    std::vector<std::pair<GLint, GLsizei>> locations;
    GLenum type = 0;
    GLsizei count = 0;
    HlslSamplerFilter filter = HlslSamplerFilter::draw;
    std::size_t constant_width() const noexcept {
        return type == GL_FLOAT ? 1 : type == GL_FLOAT_VEC4 ? 4 : 0;
    }
};
struct GlesLayerProgram final : LayerShaderBackendProgram {
    std::weak_ptr<const RendererToken> renderer;
    GLuint name = 0;
    std::map<std::string, LayerUniform, std::less<>> uniforms;
    LayerShaderLanguage language = LayerShaderLanguage::glsl_es;
    // No GL/EGL work in this destructor, even on a different thread or after
    // renderer teardown. The renderer's weak records own GL retirement.
    ~GlesLayerProgram() override = default;
    LayerShaderLanguage source_language() const noexcept override { return language; }
    GLint location(std::string_view uniform) const {
        const auto found = uniforms.find(uniform);
        return found == uniforms.end() ? -1 : found->second.locations.front().first;
    }
    template<class Function>
    void each_location(std::string_view uniform, Function function) const {
        const auto found = uniforms.find(uniform);
        if (found != uniforms.end())
            for (const auto& location : found->second.locations) function(location.first, location.second);
    }
};
bool abi_uniform(std::string_view name) {
    return name == LayerShaderAbi::back_sampler || name == LayerShaderAbi::fore_sampler
        || name == LayerShaderAbi::mask_sampler || name == LayerShaderAbi::alpha
        || name == LayerShaderAbi::color_multiply || name == LayerShaderAbi::mask_vague
        || name == LayerShaderAbi::mask_step;
}
void reflect_layer_attributes(GLuint program) {
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &count);
    if (count < 0 || count > 3) throw std::runtime_error("layer shader has an unexpected vertex interface");
    for (GLint i = 0; i < count; ++i) {
        std::array<char, 16> name{};
        GLsizei length = 0, size = 0;
        GLenum type = 0;
        glGetActiveAttrib(program, static_cast<GLuint>(i), static_cast<GLsizei>(name.size()),
                          &length, &size, &type, name.data());
        const std::string_view key(name.data(), static_cast<std::size_t>(std::max(0, length)));
        GLint expected = -1;
        if (key == LayerShaderAbi::position && type == GL_FLOAT_VEC4) expected = 0;
        if (key == LayerShaderAbi::back_coord && type == GL_FLOAT_VEC2) expected = 1;
        if (key == LayerShaderAbi::fore_coord && type == GL_FLOAT_VEC2) expected = 2;
        if (length <= 0 || size != 1 || expected < 0 || glGetAttribLocation(program, name.data()) != expected)
            throw std::invalid_argument("layer shader attributes differ from fixed native ABI");
    }
    gl_check("reflect layer shader attributes");
}
void reflect_layer_uniforms(GlesLayerProgram& result, const std::vector<HlslUniformBinding>* translated = nullptr) {
    GLint count = 0, max_name = 0;
    glGetProgramiv(result.name, GL_ACTIVE_UNIFORMS, &count);
    glGetProgramiv(result.name, GL_ACTIVE_UNIFORM_MAX_LENGTH, &max_name);
    gl_check("query layer shader uniforms");
    if (count < 0 || count > 1024 || max_name < 0 || max_name > 1028)
        throw std::length_error("layer shader reflection exceeds backend budget");
    std::vector<char> name(static_cast<std::size_t>(std::max(1, max_name)));
    std::size_t floats = 0;
    for (GLint i = 0; i < count; ++i) {
        GLsizei length = 0, size = 0;
        GLenum type = 0;
        glGetActiveUniform(result.name, static_cast<GLuint>(i), static_cast<GLsizei>(name.size()),
                           &length, &size, &type, name.data());
        gl_check("reflect layer shader uniform");
        if (length <= 0 || static_cast<std::size_t>(length) >= name.size() || size <= 0 || size > 4096)
            throw std::runtime_error("invalid layer shader uniform reflection");
        std::string key(name.data(), static_cast<std::size_t>(length));
        const bool array = key.size() >= 3 && key.compare(key.size() - 3, 3, "[0]") == 0;
        if (array) key.resize(key.size() - 3);
        const HlslUniformBinding* alias = nullptr;
        if (translated) {
            const auto found = std::find_if(translated->begin(), translated->end(), [&](const auto& binding) { return binding.uniform == key; });
            if (found == translated->end())
                throw std::invalid_argument("active HLSL GLES uniform has no reflected logical binding: " + key);
            alias = &*found;
            const GLenum expected = alias->type == HlslUniformType::scalar ? GL_FLOAT
                : alias->type == HlslUniformType::packed_float4_array ? GL_FLOAT_VEC4
                : alias->type == HlslUniformType::color_multiply ? GL_FLOAT_VEC3 : GL_SAMPLER_2D;
            if (type != expected || static_cast<std::size_t>(size) > alias->count)
                throw std::invalid_argument("HLSL reflection differs from linked GLES uniform");
            key = alias->name;
        }
        if (key.size() > 1024) throw std::length_error("layer shader uniform name exceeds backend budget");
        if (key.find_first_of("[].") != key.npos)
            throw std::invalid_argument("layer shader struct uniforms are unsupported: " + key);
        const bool packed = alias && alias->type == HlslUniformType::packed_float4_array;
        if (abi_uniform(key)) {
            GLenum expected = GL_FLOAT;
            if (key == LayerShaderAbi::color_multiply) expected = GL_FLOAT_VEC3;
            else if (key == LayerShaderAbi::back_sampler || key == LayerShaderAbi::fore_sampler
                     || key == LayerShaderAbi::mask_sampler) expected = GL_SAMPLER_2D;
            if (type != expected || array || size != 1)
                throw std::invalid_argument("layer shader ABI uniform has wrong type: " + key);
        } else if (!packed && type != GL_FLOAT && (type != GL_SAMPLER_2D || array || size != 1)) {
            throw std::invalid_argument("layer shader requires unsupported uniform type: " + key);
        }
        LayerUniform uniform;
        const auto location = glGetUniformLocation(result.name, name.data());
        uniform.type = type;
        uniform.count = size;
        if (alias) uniform.filter = alias->filter;
        if (location < 0) throw std::runtime_error("active layer uniform has no location: " + key);
        uniform.locations.emplace_back(location, size);
        if (const auto width = uniform.constant_width(); width && !abi_uniform(key)) {
            const auto components = static_cast<std::size_t>(size) * width;
            if (components > 16384 - floats)
                throw std::length_error("layer shader float uniforms exceed backend budget");
            floats += components;
        }
        const auto prior = result.uniforms.find(key);
        if (prior == result.uniforms.end()) result.uniforms.emplace(std::move(key), std::move(uniform));
        else {
            if (!alias || prior->second.type != type || prior->second.filter != uniform.filter)
                throw std::invalid_argument("duplicate layer shader reflected uniform");
            prior->second.locations.emplace_back(location, size);
            prior->second.count = std::max(prior->second.count, size);
        }
    }
    gl_check("locate layer shader uniforms");
}
Sampling layer_sampling(const GlesLayerProgram& program, std::string_view name, Sampling fallback) {
    const auto found = program.uniforms.find(name);
    if (found == program.uniforms.end() || found->second.filter == HlslSamplerFilter::draw) return fallback;
    return found->second.filter == HlslSamplerFilter::linear ? Sampling::linear : Sampling::nearest;
}
bool unbound_user_sampler(std::string_view name, const LayerUniform& uniform,
                          const LayerShaderDrawBinding& binding) {
    return !abi_uniform(name) && uniform.type == GL_SAMPLER_2D
        && std::none_of(binding.textures.begin(), binding.textures.end(),
                        [name](const auto& texture) { return texture.name == name; });
}
bool validate_layer_draw(const DrawQuad& command, const LayerShaderDrawBinding& binding,
                         const GlesLayerProgram& program, GLint max_units,
                         GlesRenderer::MissingUserSampler missing_user_sampler) {
    validate_layer_shader_draw_binding(binding);
    const auto user_units = static_cast<std::size_t>(max_units) - LayerShaderAbi::first_user_unit;
    if (binding.textures.size() > user_units)
        throw std::length_error("layer shader draw exceeds driver sampler unit budget");
    for (const auto& constant : binding.constants) {
        const auto uniform = program.uniforms.find(constant.name);
        if (uniform == program.uniforms.end()) continue;
        const auto width = uniform->second.constant_width();
        if (!width || constant.values.size() % width
            || constant.values.size() / width > static_cast<std::size_t>(uniform->second.count))
            throw std::invalid_argument("layer shader constant differs from active float uniform: " + constant.name);
    }
    for (const auto& texture : binding.textures) {
        const auto uniform = program.uniforms.find(texture.name);
        if (uniform != program.uniforms.end() && uniform->second.type != GL_SAMPLER_2D)
            throw std::invalid_argument("layer shader texture differs from active sampler: " + texture.name);
    }
    bool needs_transparent = false;
    for (const auto& uniform : program.uniforms) {
        if (!unbound_user_sampler(uniform.first, uniform.second, binding)) continue;
        if (missing_user_sampler == GlesRenderer::MissingUserSampler::reject)
            throw std::invalid_argument("active layer shader sampler has no image binding: "
                + uniform.first + " (" + binding.program->source.id + ")");
        needs_transparent = true;
    }
    if (needs_transparent && binding.textures.size() == user_units)
        throw std::length_error("layer shader null sampler exceeds driver sampler unit budget");
    // GLES2 has texture-object filtering, not separate sampler objects. A shared
    // image cannot satisfy two different filters in the same draw.
    std::map<const RgbaImage*, Sampling> filters;
    std::map<const RgbaImage*, Sampling> final_filters;
    if (command.image)
        final_filters[command.image.get()] = layer_sampling(program, LayerShaderAbi::fore_sampler, command.sampling);
    for (const auto& texture : binding.textures)
        final_filters[texture.image.get()] = layer_sampling(program, texture.name, command.sampling);
    for (const auto& uniform : program.uniforms) {
        if (uniform.second.type != GL_SAMPLER_2D) continue;
        const auto texture = std::find_if(binding.textures.rbegin(), binding.textures.rend(),
            [&](const auto& value) { return value.name == uniform.first; });
        const auto* image = texture != binding.textures.rend() ? texture->image.get()
            : uniform.first == LayerShaderAbi::fore_sampler ? command.image.get() : nullptr;
        if (!image) continue;
        const auto sampling = layer_sampling(program, uniform.first, command.sampling);
        const auto prior = filters.emplace(image, sampling);
        if (!prior.second && prior.first->second != sampling)
            throw std::invalid_argument("layer shader shared image requires conflicting sampler filters");
        if (final_filters.at(image) != sampling)
            throw std::invalid_argument("layer shader ordered image bindings overwrite an active sampler filter");
    }
    return needs_transparent;
}
#if SELENIS_HAS_SERICA
template<class F> decltype(auto) with_motion_context(F&& call) {
    try { return call(); }
    catch (const serica::PsbGlesContextLost& e) { throw GlesContextLost(e.what()); }
}

class StageMotionRenderer final : public serica::PsbFrameRenderer {
    std::shared_ptr<serica::PsbFrameRenderer> service_;
public:
    explicit StageMotionRenderer(std::shared_ptr<serica::PsbFrameRenderer> service) : service_(std::move(service)) {}
    bool accepts_bc3_atlases() const noexcept override { return service_->accepts_bc3_atlases(); }
    bool supports_current_target() const noexcept override { return service_->supports_current_target(); }
    void render(const serica::psb::GpuFramePlan& plan, serica::MutableRgbaPixels out) override {
        with_motion_context([&] { service_->render(plan, out); });
    }
    std::optional<serica::RgbaImage> render_image(const serica::psb::GpuFramePlan& plan) override {
        return with_motion_context([&] { return service_->render_image(plan); });
    }
    void render_current(const std::shared_ptr<const serica::PsbModel>& model, const serica::psb::Pose& pose) override {
        with_motion_context([&] { service_->render_current(model, pose); });
    }
    serica::PsbGpuStats stats() const override { return service_->stats(); }
};
#endif
} // namespace

struct GlesRenderer::Impl {
    const std::thread::id owner = std::this_thread::get_id();
    const Options options;
    explicit Impl(Options requested) : options(requested) {}
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLConfig config{};
    void* bound_native_window = nullptr;
    EGLSurface window_surface = EGL_NO_SURFACE;
    bool reference_display = false, initialized = false, persistent_context = false;
    GLuint program = 0, buffer = 0;
    GLint tint = -1, textured = -1, flip_image_y = -1, sampler = -1, max_texture = 0, max_units = 0;
    GLint rule_sampler = -1, ruled = -1, rule_params = -1;
    GLint ordinary_mask_sampler = -1, masked = -1;
    GLint ordinary_mask_params = -1, blend_mode = -1;
    GLint negative_color = -1, grayscale_color = -1, rgbx_padding = -1;
    GLint target_format = -1, target_back = -1, target_size = -1;
    std::array<GLint, 2> max_viewport{};
    bool exact_rgba8_arithmetic=false;
    Identity info;
    Stats scene_stats;
    SceneTextures scene_textures;
    SceneTargets scene_targets, intermediate_targets, displayed_targets;
    std::optional<StageViewport> displayed_viewport;
    std::uint64_t window_sequence = 0;
    bool display_is_window = false;
    void draw_display_texture(const StageViewport& viewport);
    std::vector<unsigned char> read_buffer, recycled_frame_pixels;
    std::shared_ptr<const RendererToken> token = std::make_shared<RendererToken>();
    std::shared_ptr<GlesTexturePool> texture_pool;
#if SELENIS_HAS_SERICA
    std::unique_ptr<serica::PsbGlesContext> motion_context;
#endif
    std::shared_ptr<const GlesTextureBacking>* next_target_backing = nullptr;
    struct ProgramRecord {
        GLuint name;
        std::weak_ptr<GlesLayerProgram> retained;
        std::size_t source_bytes;
        LayerShaderSource source;
    };
    std::vector<ProgramRecord> layer_programs;
    using ResetCallback = std::function<void(bool)>;
    std::map<const void*, std::shared_ptr<ResetCallback>> reset_listeners;

    void reap_programs() {
        glUseProgram(0);
        auto entry = layer_programs.begin();
        while (entry != layer_programs.end()) {
            if (entry->retained.expired()) {
                glDeleteProgram(entry->name);
                entry = layer_programs.erase(entry);
            } else ++entry;
        }
        gl_check("retire unused layer shaders");
    }
    struct FrameAdmission {
        std::map<const RgbaImage*, std::size_t> images;
        SceneTextures::MaskSources<RuleTransitionMask> masks;
        SceneTextures::MaskSources<OrdinaryMaskImage> ordinary_masks;
        std::size_t texture_bytes = 0;
        bool needs_back = false, needs_white = false, needs_transparent = false;
        std::vector<const DrawQuad*> qualified;
        std::size_t auxiliary_bytes = 0, auxiliary_count = 0;
    };
    FrameAdmission admit_frame(const DrawList& list, unsigned raw_format, RenderLimits limits,
                              bool pending_color_key = false) const;
    void validate_raw_bindings(const DrawList& list) const;
    const GlesLayerProgram& layer_program(const LayerShaderDrawBinding& binding) const {
        if (!binding.program || !binding.program->backend)
            throw std::invalid_argument("layer shader draw has no executable");
        const auto* executable = dynamic_cast<const GlesLayerProgram*>(binding.program->backend.get());
        if (!executable || executable->renderer.lock() != token)
            throw std::invalid_argument("layer shader executable belongs to a foreign or dead renderer");
        return *executable;
    }

    void require_owner() const {
        if (owner != std::this_thread::get_id()) throw std::logic_error("GlesRenderer requires its owner thread");
    }
    GLuint copy_backing_texture(GLuint source,unsigned width,unsigned height,bool unassociate) {
        GLuint dst = texture_pool ? texture_pool->try_acquire_gl(width, height, false) : 0;
        if (!dst) dst = SceneTargets::make(width, height, nullptr);
        struct Unpublished { GLuint name; ~Unpublished(){if(name)glDeleteTextures(1,&name);} } held{dst};

        if (!texture_pool->read_fbo) {
            glGenFramebuffers(1, &texture_pool->read_fbo);
            if (!texture_pool->read_fbo) {
                throw std::runtime_error("GL returned backing upright FBO zero");
            }
        }
        GLint prev_fbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, texture_pool->read_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
            throw std::runtime_error("incomplete GLES backing upright FBO");
        }
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glDisable(GL_DITHER);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(program);
        glUniform1i(target_format,unassociate?3:1);
        glUniform1i(blend_mode, 0);
        glUniform1i(negative_color, 0);
        glUniform1i(grayscale_color, 0);
        glUniform1i(rgbx_padding, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, source);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glUniform1i(sampler, 0);
        glUniform1i(textured, 1);
        glUniform1i(flip_image_y,unassociate?1:0);
        glUniform1i(ruled, 0);
        glUniform1i(masked, 0);
        glUniform4f(tint, 1.0f, 1.0f, 1.0f, 1.0f);
        const GLfloat quad[] = {
            -1.0f,  1.0f, 0.0f, 0.0f,
             1.0f,  1.0f, 1.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 1.0f,
            -1.0f,  1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 1.0f,
            -1.0f, -1.0f, 0.0f, 1.0f,
        };
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDisableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
        gl_check("copy GLES texture backing");
        return std::exchange(held.name,GLuint(0));
    }
    GLuint ensure_upright_texture(const GlesTextureBacking& backing) {
        if (!backing.upright_texture)
            backing.upright_texture=copy_backing_texture(backing.texture,backing.width,backing.height,false);
        return backing.upright_texture;
    }
    bool try_context(EGLint surfaces, EGLint version, EGLint& error) {
        const EGLint renderable = version == 3 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT;
        const EGLint config_attributes[] = {
            EGL_SURFACE_TYPE, surfaces, EGL_RENDERABLE_TYPE, renderable,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE};
        EGLConfig candidate_config{};
        EGLint count = 0;
        if (!eglChooseConfig(display, config_attributes, &candidate_config, 1, &count)) {
            error = eglGetError();
            return false;
        }
        if (count != 1) return false;

        const EGLint pbuffer_attributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        const auto candidate_surface = eglCreatePbufferSurface(display, candidate_config, pbuffer_attributes);
        if (candidate_surface == EGL_NO_SURFACE) {
            error = eglGetError();
            return false;
        }
        const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE};
        const auto candidate_context =
            eglCreateContext(display, candidate_config, EGL_NO_CONTEXT, context_attributes);
        if (candidate_context != EGL_NO_CONTEXT &&
            eglMakeCurrent(display, candidate_surface, candidate_surface, candidate_context)) {
            config = candidate_config;
            surface = candidate_surface;
            context = candidate_context;
            info.context_client_version = static_cast<unsigned>(version);
            return true;
        }

        error = eglGetError();
        if (candidate_context != EGL_NO_CONTEXT) eglDestroyContext(display, candidate_context);
        eglDestroySurface(display, candidate_surface);
        if (error == EGL_CONTEXT_LOST) egl_error("create EGL/GLES context", error);
        return false;
    }
    void select_context() {
        EGLint error = EGL_SUCCESS;
        // Keep the native-window path when the display can supply it.
        for (EGLint surfaces : {EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_PBUFFER_BIT}) {
            if (options.prefer_gles3 && try_context(surfaces, 3, error)) return;
            if (try_context(surfaces, 2, error)) return;
        }
        if (error != EGL_SUCCESS) egl_error("create RGBA8 EGL/GLES context", error);
        throw std::runtime_error("no RGBA8 EGL/GLES pbuffer configuration");
    }
    void initialize() {
#ifdef _WIN32
        const char* extensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
        if (!extension(extensions, "EGL_EXT_platform_base")
            || !extension(extensions, "EGL_ANGLE_platform_angle")
            || !extension(extensions, "EGL_ANGLE_platform_angle_d3d"))
            throw std::runtime_error("ANGLE EGL D3D11 platform extensions are unavailable");
        const auto get_platform_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (!get_platform_display) throw std::runtime_error("ANGLE eglGetPlatformDisplayEXT is unavailable");
        const EGLint attributes[] = {
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE, EGL_NONE};
        display = get_platform_display(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, attributes);
#elif defined(__ANDROID__)
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#else
        const char* extensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
        // Reference-tracked displays can be terminated safely, including shares.
        const bool surfaceless = extension(extensions, "EGL_MESA_platform_surfaceless");
        const bool references = extension(extensions, "EGL_KHR_display_reference");
        if (surfaceless) {
            const EGLAttrib attributes[] = {EGL_TRACK_REFERENCES_KHR, EGL_TRUE, EGL_NONE};
            display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
                                           references ? attributes : nullptr);
            reference_display = references && display != EGL_NO_DISPLAY;
        } else display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#endif
        if (display == EGL_NO_DISPLAY) egl_error("obtain offscreen EGL display");
        CurrentScope current(display);
        EGLint major = 0, minor = 0;
        if (!eglInitialize(display, &major, &minor)) egl_error("eglInitialize");
        initialized = true;
        if (major < 1 || (major == 1 && minor < 4)) throw std::runtime_error("EGL 1.4 or later required");
        if (!eglBindAPI(EGL_OPENGL_ES_API)) egl_error("eglBindAPI(GLES)");
        select_context();
        info.gl_vendor = gl_string(GL_VENDOR);
        info.gl_renderer = gl_string(GL_RENDERER);
        info.gl_version = gl_string(GL_VERSION);
        GLint high_range[2]{},high_precision=0;
        glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER,GL_HIGH_FLOAT,high_range,&high_precision);
        exact_rgba8_arithmetic=high_precision>=23 && high_range[1]>=17;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture);
        glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_units);
        glGetIntegerv(GL_MAX_VIEWPORT_DIMS, max_viewport.data());
        gl_check("query renderer limits");
        if (max_texture <= 0 || max_units < 4 || max_viewport[0] <= 0 || max_viewport[1] <= 0)
            throw std::runtime_error("invalid GL driver limits");
        {
            Shader vertex(GL_VERTEX_SHADER, vertex_source), fragment(GL_FRAGMENT_SHADER, fragment_source);
            program = glCreateProgram();
            if (!program) { gl_check("glCreateProgram"); throw std::runtime_error("GL returned program zero"); }
            glAttachShader(program, vertex.name);
            glAttachShader(program, fragment.name);
            glBindAttribLocation(program, 0, "position");
            glBindAttribLocation(program, 1, "texcoord");
            glLinkProgram(program);
            gl_check("link renderer program");
            GLint linked = GL_FALSE;
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (!linked) {
                std::array<char, 2048> log{};
                glGetProgramInfoLog(program, static_cast<GLsizei>(log.size()), nullptr, log.data());
                throw std::runtime_error(std::string("renderer program rejected: ") + log.data());
            }
            glDetachShader(program, vertex.name);
            glDetachShader(program, fragment.name);
        }
        target_format = glGetUniformLocation(program, "target_format");
        target_back = glGetUniformLocation(program, "target_back");
        target_size = glGetUniformLocation(program, "target_size");
        tint = glGetUniformLocation(program, "tint");
        textured = glGetUniformLocation(program, "textured");
        flip_image_y = glGetUniformLocation(program, "flip_image_y");
        sampler = glGetUniformLocation(program, "image");
        rule_sampler = glGetUniformLocation(program, "rule_mask");
        ruled = glGetUniformLocation(program, "ruled");
        rule_params = glGetUniformLocation(program, "rule_params");
        ordinary_mask_sampler = glGetUniformLocation(program, "ordinary_mask");
        masked = glGetUniformLocation(program, "masked");
        ordinary_mask_params = glGetUniformLocation(program, "ordinary_mask_params");
        blend_mode = glGetUniformLocation(program, "blend_mode");
        negative_color=glGetUniformLocation(program,"negative_color");
        grayscale_color=glGetUniformLocation(program,"grayscale_color");
        rgbx_padding=glGetUniformLocation(program,"rgbx_padding");
        glGenBuffers(1, &buffer);
        gl_check("initialize renderer objects");
        if (!buffer || tint < 0 || textured < 0 || flip_image_y < 0 || sampler < 0
            || rule_sampler < 0 || ruled < 0 || rule_params < 0
            || ordinary_mask_sampler < 0 || masked < 0)
            throw std::runtime_error("incomplete renderer objects");
        texture_pool = std::make_shared<GlesTexturePool>(display, surface, context, token);
        current.finish();
    }
    void abandon_lost_context() noexcept {
        if (display == EGL_NO_DISPLAY) return;
#if SELENIS_HAS_SERICA
        if (motion_context) motion_context->abandon();
#endif
        // GL names and readbacks are invalid once this EGL context is lost.
        // No old name may be deleted in the replacement context.
        const auto api = eglQueryAPI();
        if (eglBindAPI(EGL_OPENGL_ES_API) && eglGetCurrentContext() == context)
            (void)eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        (void)eglBindAPI(api);
        if (window_surface != EGL_NO_SURFACE) (void)eglDestroySurface(display, window_surface);
        if (surface != EGL_NO_SURFACE) (void)eglDestroySurface(display, surface);
        if (context != EGL_NO_CONTEXT) (void)eglDestroyContext(display, context);
        if (initialized && reference_display) (void)eglTerminate(display);
        if (texture_pool) texture_pool->renderer_token.reset();
        texture_pool.reset();
        token.reset();
        display = EGL_NO_DISPLAY;
        context = EGL_NO_CONTEXT;
        surface = window_surface = EGL_NO_SURFACE;
        bound_native_window = nullptr;
    }
    ~Impl() noexcept {
        if (owner != std::this_thread::get_id()) std::terminate();
        if (display == EGL_NO_DISPLAY) {
            if (texture_pool) texture_pool->renderer_token.reset();
            token.reset();
            return;
        }
        try {
            if (persistent_context) {
                eglBindAPI(EGL_OPENGL_ES_API);
                if (eglGetCurrentContext() == context)
                    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                persistent_context = false;
            }
            CurrentScope current(display);
            if (context != EGL_NO_CONTEXT && surface != EGL_NO_SURFACE) {
                try {
                    current.bind(surface, context);
                    if (texture_pool) texture_pool->evacuate_all_gl();
                    scene_textures.clear(); scene_targets.clear(); intermediate_targets.clear(); displayed_targets.clear();
#if SELENIS_HAS_SERICA
                    motion_context.reset();
#endif
                    if (buffer) glDeleteBuffers(1, &buffer);
                    if (program) glDeleteProgram(program);
                    for (const auto& entry : layer_programs) glDeleteProgram(entry.name);
                } catch (...) { /* Destroying the context also reclaims its GL objects. */ }
            }
#if SELENIS_HAS_SERICA
            if (motion_context) motion_context->abandon();
#endif
            if (texture_pool) texture_pool->renderer_token.reset();
            token.reset();
            const bool restored = current.restore();
            if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
            if (window_surface != EGL_NO_SURFACE) eglDestroySurface(display, window_surface);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            // Legacy/default displays are process resources, not exclusively ours.
            if (initialized && reference_display) eglTerminate(display);
            if (restored) current.release_empty_thread();
        } catch (...) {
#if SELENIS_HAS_SERICA
            if (motion_context) motion_context->abandon();
#endif
            if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
            if (window_surface != EGL_NO_SURFACE) eglDestroySurface(display, window_surface);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            if (initialized && reference_display) eglTerminate(display);
        }
    }
};

GlesRenderer::GlesRenderer() : GlesRenderer(Options{}) {}
GlesRenderer::GlesRenderer(MissingUserSampler missing_user_sampler)
    : GlesRenderer(Options{missing_user_sampler}) {}
GlesRenderer::GlesRenderer(Options options) : impl_(std::make_unique<Impl>(options)) {
    impl_->initialize();
}
GlesRenderer::~GlesRenderer() noexcept = default;
std::shared_ptr<serica::PsbFrameRenderer> GlesRenderer::psb_frame_renderer(RenderLimits limits, bool allow_coherent_pls) {
#if SELENIS_HAS_SERICA
    auto& gl=*impl_;
    gl.require_owner();
#ifdef __ANDROID__
    const auto* provider = optional_serica_api();
    if (!provider || !provider->gles || !provider->gles->make_context) return {};
    const auto make_context = provider->gles->make_context;
#else
    const auto make_context = &serica::make_psb_gles_context;
#endif
    return with_motion_context([&] {
        if (!gl.motion_context)
            gl.motion_context = make_context(gl.display, gl.surface, gl.context, gl.texture_pool);
        return std::make_shared<StageMotionRenderer>(gl.motion_context->renderer({limits.max_dimension, limits.max_frame_bytes,
            limits.max_commands, limits.max_textures, limits.max_texture_bytes}, allow_coherent_pls));
    });
#else
    (void)limits;
    (void)allow_coherent_pls;
    return {};
#endif
}
const GlesRenderer::Identity& GlesRenderer::identity() const {
    impl_->require_owner();
    return impl_->info;
}

void GlesRenderer::set_reset_listener(const void* receiver, std::function<void(bool)> callback) {
    impl_->require_owner();
    if (!receiver || !callback) throw std::invalid_argument("GPU reset requires a receiver and callback");
    if (!impl_->reset_listeners.count(receiver)
        && impl_->reset_listeners.size() >= LayerPropertyOwners::maximum_owners)
        throw std::length_error("GPU reset listener budget exceeded");
    auto owned = std::make_shared<Impl::ResetCallback>(std::move(callback));
    impl_->reset_listeners.insert_or_assign(receiver, std::move(owned));
}
void GlesRenderer::unset_reset_listener(const void* receiver) noexcept {
    if (impl_->owner != std::this_thread::get_id()) std::terminate();
    impl_->reset_listeners.erase(receiver);
}
GlesRenderer::Stats GlesRenderer::stats() const {
    impl_->require_owner();
    auto result=impl_->scene_stats;
    result.resident_image_bytes=impl_->scene_textures.rgba_bytes;
    result.resident_texture_count=impl_->scene_textures.entries.size();
    return result;
}
bool GlesRenderer::delete_source_cache(const LayerSurfaceAlias& source) {
    impl_->require_owner();
    const auto it=impl_->scene_textures.alias(source);
    if(it==impl_->scene_textures.entries.end())return false;
    CurrentScope current(impl_->display);
    current.bind(impl_->surface,impl_->context);
    impl_->scene_textures.erase(it); current.finish(); return true;
}
void GlesRenderer::notify_layer_reset(bool full) {
    impl_->require_owner();
    // Snapshot owning callback cells without copying user callable targets.
    // Removal/replacement during a callback does not invalidate this dispatch.
    std::vector<std::shared_ptr<Impl::ResetCallback>> callbacks;
    callbacks.reserve(impl_->reset_listeners.size());
    for (const auto& item : impl_->reset_listeners) callbacks.push_back(item.second);
    std::exception_ptr notification_error;
    try {
        for (const auto& callback : callbacks) (*callback)(full);
    } catch (...) {
        notification_error=std::current_exception();
    }
    if(full) {
        CurrentScope current(impl_->display);
        current.bind(impl_->surface,impl_->context);
        if (impl_->texture_pool) impl_->texture_pool->evacuate_all_gl();
        impl_->scene_textures.clear();
        impl_->scene_targets.clear(); impl_->intermediate_targets.clear();
        impl_->displayed_targets.clear(); impl_->displayed_viewport.reset();
        std::vector<unsigned char>{}.swap(impl_->read_buffer);
        std::vector<unsigned char>{}.swap(impl_->recycled_frame_pixels);
        current.finish();
    }
    if(notification_error)std::rethrow_exception(notification_error);
}
std::size_t GlesRenderer::reset_listener_count() const {
    impl_->require_owner();
    return impl_->reset_listeners.size();
}

std::shared_ptr<const LayerShaderBackendProgram>
GlesRenderer::compile_layer_shader(const LayerShaderSource& source) {
    impl_->require_owner();
    const LayerShaderLimits budget;
    if (source.fragment.empty() || source.fragment.find('\0') != source.fragment.npos)
        throw std::invalid_argument("layer shader source is empty or contains NUL");
    if (source.fragment.size() > budget.max_source_bytes || source.id.size() > budget.max_name_bytes
        || source.resource.size() > budget.max_name_bytes)
        throw std::length_error("layer shader source exceeds backend budget");
    if (layer_shader_language(source.resource) != source.language)
        throw std::invalid_argument("layer shader resource language differs from its descriptor");
    HlslCompilation translated;
    if (source.language == LayerShaderLanguage::hlsl) {
        translated = compile_layer_hlsl(source);
    }
    const auto charge = source.fragment.size() + translated.vertex.size() + translated.fragment.size();
    CurrentScope current(impl_->display);
    current.bind(impl_->surface, impl_->context);
    impl_->reap_programs();
    std::size_t held_bytes = 0;
    for (const auto& entry : impl_->layer_programs) held_bytes += entry.source_bytes;
    if (impl_->layer_programs.size() >= budget.max_programs || held_bytes > budget.max_total_source_bytes
        || charge > budget.max_total_source_bytes - held_bytes)
        throw std::length_error("retained layer shaders exceed backend program budget");
    auto executable = std::make_shared<GlesLayerProgram>();
    executable->renderer = impl_->token;
    executable->language = source.language;
    {
        Shader vertex(GL_VERTEX_SHADER, translated.vertex.empty() ? std::string_view(layer_vertex_source) : std::string_view(translated.vertex));
        Shader fragment(GL_FRAGMENT_SHADER, source.language == LayerShaderLanguage::hlsl ? translated.fragment : source.fragment);
        LayerProgramName program;
        program.name = glCreateProgram();
        if (!program.name) { gl_check("glCreateProgram(layer)"); throw std::runtime_error("GL returned layer program zero"); }
        glAttachShader(program.name, vertex.name);
        glAttachShader(program.name, fragment.name);
        glBindAttribLocation(program.name, 0, LayerShaderAbi::position.data());
        glBindAttribLocation(program.name, 1, LayerShaderAbi::back_coord.data());
        glBindAttribLocation(program.name, 2, LayerShaderAbi::fore_coord.data());
        glLinkProgram(program.name);
        gl_check("link layer shader program");
        GLint linked = GL_FALSE;
        glGetProgramiv(program.name, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char, 2048> log{};
            glGetProgramInfoLog(program.name, static_cast<GLsizei>(log.size()), nullptr, log.data());
            throw std::runtime_error(std::string("layer shader link rejected: ") + log.data());
        }
        glDetachShader(program.name, vertex.name);
        glDetachShader(program.name, fragment.name);
        executable->name = program.name;
        reflect_layer_attributes(program.name);
        reflect_layer_uniforms(*executable, source.language == LayerShaderLanguage::hlsl ? &translated.uniforms : nullptr);
        impl_->layer_programs.push_back({program.name, executable, charge, source});
        program.name = 0;
    }
    current.finish();
    return executable;
}

void GlesRenderer::Impl::validate_raw_bindings(const DrawList& list) const {
    for (const auto& draw : list.commands) {
        if (draw.shader) {
            const auto& program = layer_program(*draw.shader);
            validate_layer_draw(draw, *draw.shader, program, max_units, options.missing_user_sampler);
        }
        if (!draw.shader && draw.ordinary_mask && draw.style.mask_vague == 0)
            throw std::logic_error("raw GPU zero-vague transition has no verified finite result");
    }
}

GlesRenderer::Impl::FrameAdmission GlesRenderer::Impl::admit_frame(
        const DrawList& list, unsigned raw_format, RenderLimits limits, bool pending_color_key) const {
    if (list.width > static_cast<unsigned>(max_texture)
        || list.height > static_cast<unsigned>(max_texture)
        || list.width > static_cast<unsigned>(max_viewport[0])
        || list.height > static_cast<unsigned>(max_viewport[1]))
        throw std::length_error("frame exceeds GL driver dimensions");
    FrameAdmission result;
    auto& images=result.images;
    auto& masks=result.masks;
    auto& ordinary_masks=result.ordinary_masks;
    result.needs_back=raw_format==2;
    const auto collect_image = [&](const RgbaImage* image,const DrawQuad* source) {
        if (!image->width || !image->height || image->width > limits.max_dimension || image->height > limits.max_dimension
            || std::size_t(image->width) > limits.max_texture_bytes / image->height / 4
            || image->pixels.size() != std::size_t(image->width) * image->height * 4)
            throw std::invalid_argument("inconsistent or oversized layer render image");
        if (image->width > static_cast<unsigned>(max_texture)
            || image->height > static_cast<unsigned>(max_texture))
            throw std::length_error("image exceeds GL driver dimensions");
        const auto [found,inserted]=images.emplace(image,images.size());
        if(inserted) result.qualified.push_back(source);
        else {
            auto& candidate=result.qualified[found->second];
            if(!source || !candidate || source->source_owner!=candidate->source_owner
                    || !same_scene_owner(source->source_owner,candidate->source_owner)
                    || !same_scene_owner(source->image,candidate->image)
                    || source->captured_source_revision!=candidate->captured_source_revision)
                candidate=nullptr;
        }
        if (inserted) {
            if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
                || image->pixels.capacity() > limits.max_texture_bytes - result.texture_bytes)
                throw std::length_error("combined renderer textures exceed budget");
            result.texture_bytes += image->pixels.capacity();
        }
    };
    for (const auto& command : list.commands) {
        if (command.image) collect_image(command.image.get(),
            (command.source_owner || immutable_scene_image(&command)) ? &command : nullptr);
        if (command.rule_transition) {
            const auto* mask = command.rule_transition->mask.get();
            if (mask->width > static_cast<unsigned>(max_texture)
                || mask->height > static_cast<unsigned>(max_texture))
                throw std::length_error("rule mask exceeds GL driver dimensions");
            if (masks.emplace(mask, std::make_pair(masks.size(), command.rule_transition->mask)).second) {
                if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
                    || mask->values.capacity() > limits.max_texture_bytes - result.texture_bytes)
                    throw std::length_error("combined renderer rule textures exceed budget");
                result.texture_bytes += mask->values.capacity();
            }
        }
        if (command.ordinary_mask) {
            const auto* mask = command.ordinary_mask.get();
            if (mask->width > static_cast<unsigned>(max_texture)
                || mask->height > static_cast<unsigned>(max_texture))
                throw std::length_error("ordinary mask exceeds GL driver dimensions");
            if (ordinary_masks.emplace(mask, std::make_pair(ordinary_masks.size(), command.ordinary_mask)).second) {
                if (images.size() + masks.size() + ordinary_masks.size() > limits.max_textures
                    || mask->values.capacity() > limits.max_texture_bytes - result.texture_bytes)
                    throw std::length_error("combined renderer ordinary mask textures exceed budget");
                result.texture_bytes += mask->values.capacity();
            }
        }
        if (command.shader) {
            if (command.image && command.image->texture_alpha == TextureAlphaRole::rgbx_padding
                && !(pending_color_key && command.style.mode == LayerBlendMode::color_key))
                throw std::logic_error("user shader requires a real RGBX texture upload for padding sources");
            for (const auto& texture : command.shader->textures)
                if (texture.image->texture_alpha == TextureAlphaRole::rgbx_padding)
                    throw std::logic_error("named user shader sampler requires a real RGBX texture upload for padding sources");
            const auto& program = layer_program(*command.shader);
            const bool needs_transparent = validate_layer_draw(command, *command.shader, program, max_units,
                                                              options.missing_user_sampler);
            result.needs_transparent = result.needs_transparent || needs_transparent;
            result.needs_back = result.needs_back || program.location(LayerShaderAbi::back_sampler) >= 0;
            result.needs_white = result.needs_white || (!command.image && program.location(LayerShaderAbi::fore_sampler) >= 0)
                || (!command.ordinary_mask && !command.rule_transition);
            for (const auto& texture : command.shader->textures) collect_image(texture.image.get(),nullptr);
        }
    }
    if (images.size() + masks.size() + ordinary_masks.size()
        > static_cast<std::size_t>(std::numeric_limits<GLsizei>::max()))
        throw std::length_error("too many GL textures");
    const auto frame_bytes = std::size_t(list.width) * list.height * 4;
    const auto small_texture_count = unsigned(result.needs_white) + unsigned(result.needs_transparent);
    const auto small_texture_bytes = small_texture_count * 4U;
    if (result.needs_back && frame_bytes > std::numeric_limits<std::size_t>::max() - small_texture_bytes)
        throw std::length_error("renderer auxiliary texture byte count overflow");
    result.auxiliary_bytes = (result.needs_back ? frame_bytes : 0) + small_texture_bytes;
    result.auxiliary_count = unsigned(result.needs_back) + small_texture_count;
    // Key preparation replaces bindings and can change both count and retained
    // capacity. The prepared draw always receives exact admission before GL.
    if (!pending_color_key && (result.auxiliary_bytes > limits.max_texture_bytes - result.texture_bytes
        || images.size() + masks.size() + ordinary_masks.size() + result.auxiliary_count > limits.max_textures))
        throw std::length_error("renderer background/solid textures exceed the shared texture budget");
    return result;
}

PixelFrame GlesRenderer::render(const DrawList& input, RenderLimits limits) {
    return render_target(input, 0, limits);
}
void GlesRenderer::set_persistent_thread_context(bool enabled) {
    impl_->require_owner();
    if (impl_->display == EGL_NO_DISPLAY || impl_->context == EGL_NO_CONTEXT || impl_->surface == EGL_NO_SURFACE)
        return;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) egl_error("eglBindAPI(GLES)");
    if (enabled) {
        if (eglGetCurrentDisplay() != impl_->display || eglGetCurrentContext() != impl_->context
            || eglGetCurrentSurface(EGL_DRAW) != impl_->surface || eglGetCurrentSurface(EGL_READ) != impl_->surface) {
            if (!eglMakeCurrent(impl_->display, impl_->surface, impl_->surface, impl_->context))
                egl_error("eglMakeCurrent(persistent)");
        }
        impl_->persistent_context = true;
    } else {
        if (eglGetCurrentContext() == impl_->context) {
            if (!eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
                egl_error("eglMakeCurrent(release persistent)");
        }
        impl_->persistent_context = false;
    }
}
void GlesRenderer::recycle_frame_pixels(std::vector<unsigned char>&& pixels) noexcept {
    if (impl_->owner != std::this_thread::get_id()) return;
    if (pixels.capacity() > 0 && pixels.capacity() <= (64u << 20)) {
        impl_->recycled_frame_pixels = std::move(pixels);
    }
}
void GlesRenderer::Impl::draw_display_texture(const StageViewport& viewport) {
    glDisable(GL_DITHER);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, static_cast<GLsizei>(viewport.surface_width), static_cast<GLsizei>(viewport.surface_height));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(program);
    glUniform1i(target_format, 1);
    glUniform1i(blend_mode, 0);
    glUniform1i(negative_color, 0);
    glUniform1i(grayscale_color, 0);
    glUniform1i(rgbx_padding, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, displayed_targets.target);
    const GLint filter = viewport.identity() ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glUniform1i(sampler, 0);
    glUniform1i(textured, 1);
    glUniform1i(flip_image_y, 0);
    glUniform1i(ruled, 0);
    glUniform1i(masked, 0);
    glUniform4f(tint, 1.0f, 1.0f, 1.0f, 1.0f);
    const auto bounds = viewport.bounds();
    const auto clip_x = [&](double x) { return static_cast<GLfloat>(2 * x / viewport.surface_width - 1); };
    const auto clip_y = [&](double y) { return static_cast<GLfloat>(1 - 2 * y / viewport.surface_height); };
    const auto left = clip_x(bounds.x), right = clip_x(bounds.x + bounds.width);
    const auto top = clip_y(bounds.y), bottom = clip_y(bounds.y + bounds.height);
    const GLfloat quad[] = {
        left,  top,    0.0f, 1.0f,
        right, top,    1.0f, 1.0f,
        right, bottom, 1.0f, 0.0f,
        left,  top,    0.0f, 1.0f,
        right, bottom, 1.0f, 0.0f,
        left,  bottom, 0.0f, 0.0f,
    };
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    gl_check("draw completed stage frame");
}

PixelFrame GlesRenderer::render_displayed(const DrawList& input, RenderLimits limits) {
    impl_->require_owner();
    impl_->display_is_window = false;
    impl_->displayed_viewport.reset();
    auto frame = render_target(input, 0, limits, FrameOutput::displayed);
    impl_->displayed_viewport = stage_viewport(input.width, input.height, input.width, input.height);
    return frame;
}

bool GlesRenderer::present_window(const DrawList& input, void* native_window,
                                  unsigned window_width, unsigned window_height,
                                  RenderLimits limits) {
    if (!window_width || !window_height) return false;
    return present_window(input, native_window,
        stage_viewport(input.width, input.height, window_width, window_height), limits);
}

bool GlesRenderer::present_window(const DrawList& input, void* native_window,
                                  const StageViewport& viewport, RenderLimits limits) {
    impl_->require_owner();
    if (!native_window || !viewport.surface_width || !viewport.surface_height) return false;
    if (viewport.stage_width != input.width || viewport.stage_height != input.height
        || !std::isfinite(viewport.scale) || viewport.scale <= 0
        || !std::isfinite(viewport.anchor_x) || !std::isfinite(viewport.anchor_y))
        throw std::invalid_argument("invalid Stage viewport for the display frame");
    if (viewport.surface_width > static_cast<unsigned>(impl_->max_viewport[0])
        || viewport.surface_height > static_cast<unsigned>(impl_->max_viewport[1]))
        throw std::length_error("window viewport exceeds GLES dimensions");
    impl_->display_is_window = false;
    impl_->displayed_viewport.reset();
    (void)render_target(input, 0, limits, FrameOutput::window);
    if (!impl_->displayed_targets.target) return false;
    if (impl_->bound_native_window != native_window || impl_->window_surface == EGL_NO_SURFACE) {
        if (impl_->window_surface != EGL_NO_SURFACE) {
            eglDestroySurface(impl_->display, impl_->window_surface);
            impl_->window_surface = EGL_NO_SURFACE;
        }
        impl_->window_surface = eglCreateWindowSurface(
            impl_->display, impl_->config, reinterpret_cast<EGLNativeWindowType>(native_window), nullptr);
        if (impl_->window_surface == EGL_NO_SURFACE) {
            const auto error = eglGetError();
            impl_->bound_native_window = nullptr;
            if (error == EGL_CONTEXT_LOST) egl_error("eglCreateWindowSurface", error);
            return false;
        }
        impl_->bound_native_window = native_window;
        CurrentScope swap_scope(impl_->display);
        swap_scope.bind(impl_->window_surface, impl_->context);
        (void)eglSwapInterval(impl_->display, 0);
        swap_scope.finish();
    }
    CurrentScope win_scope(impl_->display);
    win_scope.bind(impl_->window_surface, impl_->context);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    impl_->draw_display_texture(viewport);
    const bool swapped = eglSwapBuffers(impl_->display, impl_->window_surface) == EGL_TRUE;
    if (!swapped) {
        const auto error = eglGetError();
        if (error == EGL_CONTEXT_LOST) egl_error("eglSwapBuffers", error);
    }
    win_scope.finish();
    if (swapped) {
        impl_->displayed_viewport = viewport;
        impl_->display_is_window = true;
        if (impl_->window_sequence != std::numeric_limits<std::uint64_t>::max()) ++impl_->window_sequence;
    }
    return swapped;
}

void GlesRenderer::release_window() {
    impl_->require_owner();
    if (impl_->window_surface != EGL_NO_SURFACE) {
        if (!eglDestroySurface(impl_->display, impl_->window_surface)) egl_error("eglDestroySurface(window)");
        impl_->window_surface = EGL_NO_SURFACE;
    }
    impl_->bound_native_window = nullptr;
    impl_->displayed_viewport.reset();
}

bool GlesRenderer::has_lost_context() const {
    impl_->require_owner();
    if (impl_->context == EGL_NO_CONTEXT) return true;
    try {
        CurrentScope current(impl_->display);
        current.bind(impl_->surface, impl_->context, true);
        const bool lost = glGetError() == gl_context_lost;
        current.finish();
        return lost;
    } catch (const GlesContextLost&) {
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

void GlesRenderer::recover_context() {
    impl_->require_owner();
    auto replacement = std::make_unique<Impl>(impl_->options);
    auto lost = std::exchange(impl_, std::move(replacement));
    lost->abandon_lost_context();
    try {
        impl_->initialize();
        // Recreate every retained executable, including an older binding held
        // by a draw list after its logical name was overwritten in Lua.
        std::vector<std::shared_ptr<const LayerShaderBackendProgram>> programs;
        std::vector<std::shared_ptr<GlesLayerProgram>> holders;
        programs.reserve(lost->layer_programs.size());
        holders.reserve(lost->layer_programs.size());
        for (const auto& record : lost->layer_programs) {
            if (auto holder = record.retained.lock()) {
                programs.push_back(compile_layer_shader(record.source));
                holders.push_back(std::move(holder));
            }
        }
        if (lost->persistent_context) set_persistent_thread_context(true);
#if SELENIS_HAS_SERICA
        if (lost->motion_context) {
            with_motion_context([&] {
                lost->motion_context->restore(impl_->display, impl_->surface, impl_->context, impl_->texture_pool);
            });
            impl_->motion_context = std::move(lost->motion_context);
        }
#endif
        // All context creation, shader linking and allocation has succeeded.
        // Swap stable handles only here, so a failed retry cannot split them.
        for (std::size_t index = 0; index < holders.size(); ++index) {
            auto& entry = impl_->layer_programs[index];
            const auto fresh = entry.retained.lock();
            auto& handle = holders[index];
            handle->renderer = fresh->renderer;
            handle->name = fresh->name;
            handle->uniforms.swap(fresh->uniforms);
            entry.retained = handle;
        }
        impl_->reset_listeners.swap(lost->reset_listeners);
    } catch (...) {
        auto incomplete = std::exchange(impl_, std::move(lost));
        throw;
    }
}

std::optional<StageFrameCapture> GlesRenderer::capture_displayed(RenderLimits limits) {
    impl_->require_owner();
    if (!impl_->displayed_viewport || !impl_->displayed_targets.target) return {};
    const auto viewport = *impl_->displayed_viewport;
    validate_draw_list({viewport.surface_width, viewport.surface_height, {0,0,0,1}, {}}, limits);
    if (viewport.surface_width > static_cast<unsigned>(impl_->max_texture)
        || viewport.surface_height > static_cast<unsigned>(impl_->max_texture)
        || viewport.surface_width > static_cast<unsigned>(impl_->max_viewport[0])
        || viewport.surface_height > static_cast<unsigned>(impl_->max_viewport[1]))
        throw std::length_error("display capture exceeds GLES dimensions");
    const auto stride = std::size_t(viewport.surface_width) * 4;
    const auto bytes = stride * viewport.surface_height;
    StageFrameCapture captured{{viewport.surface_width, viewport.surface_height,
                               std::vector<unsigned char>(bytes)}, viewport.anchor_x, viewport.anchor_y};
    CurrentScope current(impl_->display);
    current.bind(impl_->surface, impl_->context);
    if (viewport.identity()) {
        glBindFramebuffer(GL_FRAMEBUFFER, impl_->displayed_targets.fbo);
    } else {
        // Replay only the window projection of the retained color texture.
        // The Scene, custom shaders, and animation producers are untouched.
        auto& target = impl_->scene_targets;
        glActiveTexture(GL_TEXTURE0);
        target.release_unused(viewport.surface_width, viewport.surface_height, false, false, false);
        target.bind(viewport.surface_width, viewport.surface_height, false, false, false, impl_->texture_pool.get());
        impl_->draw_display_texture(viewport);
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, static_cast<GLsizei>(viewport.surface_width), static_cast<GLsizei>(viewport.surface_height),
                 GL_RGBA, GL_UNSIGNED_BYTE, captured.frame.pixels.data());
    gl_check("read completed display frame");
    for (unsigned y = 0; y < viewport.surface_height / 2; ++y) {
        auto* top_row = captured.frame.pixels.data() + y * stride;
        auto* bottom_row = captured.frame.pixels.data() + (viewport.surface_height - 1 - y) * stride;
        std::swap_ranges(top_row, top_row + stride, bottom_row);
    }
    current.finish();
    return captured;
}

void GlesRenderer::validate_intermediate(const DrawList& list, unsigned format, RenderLimits limits) const {
    impl_->require_owner();
    if (format != 1 && format != 2) throw std::invalid_argument("unknown GLES raw target format");
    validate_draw_list(list, limits);
    impl_->validate_raw_bindings(list);
    const bool has_color_key=std::any_of(list.commands.begin(),list.commands.end(),
        [](const DrawQuad& q){return q.style.mode==LayerBlendMode::color_key;});
    // Color-key preparation can replace an RGBX input and change its retained
    // capacity. Its draws always rasterize and admit the prepared bindings.
    (void)impl_->admit_frame(list,format,limits,has_color_key);
}
std::optional<RgbaImage> GlesRenderer::render_transition_surface(const DrawList& list,RenderLimits limits) {
    impl_->require_owner();
    validate_draw_list(list,limits);
    if (!impl_->texture_pool || !impl_->exact_rgba8_arithmetic) return {};
    const auto bytes=std::size_t(list.width)*list.height*4;
    if (limits.max_textures<2 || bytes>=limits.max_texture_bytes) return {};
    // The conversion pass briefly holds the associated render target and
    // the independently owned straight texture at the same time.
    --limits.max_textures;limits.max_texture_bytes-=bytes;
    std::shared_ptr<const GlesTextureBacking> backing;
    struct Guard {
        std::shared_ptr<const GlesTextureBacking>*& slot;
        ~Guard(){slot=nullptr;}
    } guard{impl_->next_target_backing};
    impl_->next_target_backing=&backing;
    try { (void)render_target(list,0,limits,FrameOutput::transition); }
    catch (const std::length_error&) {return {};} // Let the ordinary capture enforce its original limits.
    if (!backing) throw std::logic_error("transition capture did not publish its texture");
    return RgbaImage{list.width,list.height,RgbaPixels(std::move(backing),bytes)};
}

bool android_player::WindowOutputAccess::owns(const GlesRenderer& renderer,const RgbaImage& image) noexcept {
    const auto* backing=dynamic_cast<const GlesTextureBacking*>(image.pixels.gpu_backing().get());
    return backing && backing->texture && backing->renderer_token.lock()==renderer.impl_->token
        && backing->pool.lock()==renderer.impl_->texture_pool
        && image.width==backing->width && image.height==backing->height;
}
android_player::SubmittedWindow android_player::WindowOutputAccess::submitted(const GlesRenderer& renderer) noexcept {
    return {renderer.impl_->token,renderer.impl_->window_sequence};
}
bool android_player::WindowOutputAccess::retained(const GlesRenderer& renderer,const SubmittedWindow& stamp,
                                                  const void* window,const StageViewport& v) {
    const auto& s=*renderer.impl_;
    if (!window || !s.display_is_window || !s.displayed_viewport || !s.displayed_targets.target || !s.displayed_targets.fbo
        || s.bound_native_window!=window || s.window_surface==EGL_NO_SURFACE || s.context==EGL_NO_CONTEXT
        || !stamp.sequence || stamp.sequence==std::numeric_limits<std::uint64_t>::max() || stamp.sequence!=s.window_sequence
        || stamp.context.owner_before(s.token) || s.token.owner_before(stamp.context)) return false;
    const auto& last=*s.displayed_viewport;
    if (last.stage_width!=v.stage_width || last.stage_height!=v.stage_height
        || last.surface_width!=v.surface_width || last.surface_height!=v.surface_height
        || last.scale!=v.scale || last.input_ratio!=v.input_ratio || last.anchor_x!=v.anchor_x || last.anchor_y!=v.anchor_y
        || eglGetCurrentDisplay()!=s.display || eglGetCurrentContext()!=s.context) return false;
    gl_check("reuse last submitted window frame");
    return true;
}
RgbaImage GlesRenderer::render_intermediate(const DrawList& input, unsigned format, RenderLimits limits) {
    impl_->require_owner();
    if (format != 1 && format != 2) throw std::invalid_argument("unknown GLES raw target format");
    validate_draw_list(input, limits);
    impl_->validate_raw_bindings(input);
    std::shared_ptr<const GlesTextureBacking> backing;
    struct Guard {
        std::shared_ptr<const GlesTextureBacking>*& slot;
        ~Guard() { slot = nullptr; }
    } guard{impl_->next_target_backing};
    impl_->next_target_backing = &backing;
    auto target = render_target(input, format, limits);
    if (backing) {
        return {target.width, target.height,
                RgbaPixels(std::move(backing), std::size_t(target.width) * target.height * 4)};
    }
    return {target.width, target.height, std::move(target.pixels)};
}
PixelFrame GlesRenderer::render_target(const DrawList& input, unsigned raw_format, RenderLimits limits,
                                       FrameOutput output) {
    impl_->require_owner();
    auto* const out_backing = impl_->next_target_backing;
    using Clock=std::chrono::steady_clock;
    const auto started=Clock::now();
    if (!raw_format) validate_associated_frame_blends(input, limits);
    const auto prepared = prepare_layer_color_key_draws(input, limits);
    const auto& list = prepared;
    validate_draw_list(list, limits);
    const auto [images,masks,ordinary_masks,texture_bytes,needs_back,needs_white,needs_transparent,
                qualified,auxiliary_bytes,auxiliary_count] = impl_->admit_frame(list,raw_format,limits);
    std::set<const RgbaImage*> shader_images;
    for (const auto& command : list.commands) {
        if (!command.shader) continue;
        if (command.image) shader_images.insert(command.image.get());
        for (const auto& texture : command.shader->textures)
            if (texture.image) shader_images.insert(texture.image.get());
    }
    PixelFrame frame{list.width, list.height, {}};
    const bool is_intermediate = out_backing && impl_->texture_pool;
    const bool skip_readback = is_intermediate || output == FrameOutput::window;
    if (!skip_readback) {
        const auto bytes = std::size_t(list.width) * list.height * 4;
        if (!impl_->recycled_frame_pixels.empty()) {
            frame.pixels = std::move(impl_->recycled_frame_pixels);
        }
        frame.pixels.resize(bytes);
    }
    CurrentScope current(impl_->display);
    current.bind(impl_->surface, impl_->context);
    impl_->reap_programs();
    {
        FrameObjects objects(images.size() + masks.size() + ordinary_masks.size());
        std::vector<bool> image_y_flipped(images.size(), false);
        glActiveTexture(GL_TEXTURE0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        auto& pool = is_intermediate ? impl_->intermediate_targets
            : output == FrameOutput::scratch ? impl_->scene_targets : impl_->displayed_targets;
        auto& cache=impl_->scene_textures;
        auto& stats=impl_->scene_stats;
        pool.release_unused(list.width,list.height,needs_back,needs_white,needs_transparent);
        cache.reserve_frame(images,qualified,masks,ordinary_masks,limits.max_texture_bytes-texture_bytes-auxiliary_bytes,
            limits.max_textures-images.size()-masks.size()-ordinary_masks.size()-auxiliary_count);
        const auto prepare_end=Clock::now();
        if(pool.bind(list.width,list.height,needs_back,needs_white,needs_transparent,impl_->texture_pool.get()))
            ++stats.framebuffer_reuses;
        for (const auto& entry : images) {
            const auto& image = *entry.first;
            const auto index=entry.second;
            const auto* draw=qualified[index];
            const auto* backing = dynamic_cast<const GlesTextureBacking*>(image.pixels.gpu_backing().get());
            if (backing && backing->renderer_token.lock() == impl_->token && backing->texture != 0) {
                if (shader_images.count(entry.first)) {
                    objects.textures[index] = impl_->ensure_upright_texture(*backing);
                    image_y_flipped[index] = false;
                } else {
                    objects.textures[index] = backing->texture;
                    image_y_flipped[index] = true;
                }
                if (backing->sampled_in_scene) ++stats.image_cache_hits;
                backing->sampled_in_scene = true;
                continue;
            }
            if (const auto hit=cache.find(entry.first,draw,stats.frames+1)) {
                objects.textures[index]=hit;
                ++stats.image_cache_hits;
                continue;
            }
            objects.create(index);
            glBindTexture(GL_TEXTURE_2D, objects.textures[entry.second]);
            texture_parameters();
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(image.width),
                         static_cast<GLsizei>(image.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, image.pixels.data());
            gl_check("upload source RGBA image");
            ++stats.image_uploads; stats.image_upload_bytes+=image.pixels.size();
            if (cache.publish(draw,objects.textures[index],stats.frames+1)) objects.transfer_last();
        }
        const auto upload_masks = [&](const auto& draws, std::size_t base, const char* error_scope) {
            for (const auto& entry : draws) {
                const auto& [slot, mask] = entry.second;
                const auto index = base + slot;
                if (const auto hit = cache.find_mask(mask, stats.frames + 1)) {
                    objects.textures[index] = hit;
                    continue;
                }
                objects.create(index);
                const auto texture = objects.textures[index];
                if (!texture) throw std::runtime_error("GL returned mask texture zero");
                glBindTexture(GL_TEXTURE_2D, texture);
                texture_parameters();
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, static_cast<GLsizei>(mask->width),
                             static_cast<GLsizei>(mask->height), 0, GL_ALPHA, GL_UNSIGNED_BYTE, mask->values.data());
                gl_check(error_scope);
                ++stats.mask_uploads;
                stats.mask_upload_bytes += mask->values.size();
                cache.publish_mask(mask, texture, stats.frames + 1);
                objects.transfer_last();
            }
        };
        upload_masks(masks, images.size(), "upload grayscale rule mask");
        upload_masks(ordinary_masks, images.size() + masks.size(), "upload ordinary grayscale mask");
        const auto upload_end=Clock::now();
        glViewport(0, 0, static_cast<GLsizei>(list.width), static_cast<GLsizei>(list.height));
        glDisable(GL_DITHER);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        const auto clear_scale = raw_format ? 1.0 : list.clear.a;
        glClearColor(static_cast<GLfloat>(list.clear.r * clear_scale),
                     static_cast<GLfloat>(list.clear.g * clear_scale),
                     static_cast<GLfloat>(list.clear.b * clear_scale), static_cast<GLfloat>(list.clear.a));
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBindBuffer(GL_ARRAY_BUFFER, impl_->buffer);
        gl_check("configure renderer draw state");
        const PixelRect full{0, 0, static_cast<int>(list.width), static_cast<int>(list.height)};
        for (const auto& command : list.commands) {
            const auto& r = command.bounds;
            const auto& t = command.transform;
            if (!r.width || !r.height || (!command.shader && !command.tint.a) || t.a*t.d == t.b*t.c) continue;
            const auto clip = command.clip ? intersect_pixels(full, *command.clip) : full;
            if (!clip.width || !clip.height) continue;
            glEnable(GL_SCISSOR_TEST);
            glScissor(clip.x, static_cast<int>(list.height) - clip.y - clip.height, clip.width, clip.height);
            double u0 = 0, v0 = 0, u1 = 1, v1 = 1;
            if (command.image) {
                const auto& image = *command.image;
                if (command.source || command.source_rectangle) {
                    const auto s = image_source_rectangle(command);
                    if (!s.width || !s.height) continue;
                    u0 = double(s.x) / image.width; v0 = double(s.y) / image.height;
                    u1 = (double(s.x) + s.width) / image.width;
                    v1 = (double(s.y) + s.height) / image.height;
                }
            }
            const auto bind_image = [&](unsigned unit, GLuint texture, Sampling sampling) {
                glActiveTexture(GL_TEXTURE0 + unit);
                glBindTexture(GL_TEXTURE_2D, texture);
                if (texture) {
                    const GLint filter = sampling == Sampling::linear ? GL_LINEAR : GL_NEAREST;
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
                }
            };
            if (command.shader) {
                const auto& binding = *command.shader;
                const auto& program = impl_->layer_program(binding);
                glUseProgram(program.name);
                // Resource output is straight RGBA. Adapt to Bridge's associated
                // frame format without altering the resource GLSL body.
                if (raw_format == 2) glDisable(GL_BLEND);
                else if (raw_format == 1) {
                    glEnable(GL_BLEND);
                    switch (command.style.mode) {
                    case LayerBlendMode::additive: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                    case LayerBlendMode::multiply: glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_SRC_ALPHA, GL_ONE); break;
                    case LayerBlendMode::screen: glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                    default: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE); break;
                    }
                } else switch (command.style.mode) {
                case LayerBlendMode::additive: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                case LayerBlendMode::multiply: glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_SRC_ALPHA, GL_ONE); break;
                case LayerBlendMode::screen: glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                default: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;
                }
                bind_image(LayerShaderAbi::back_unit, program.location(LayerShaderAbi::back_sampler) >= 0 ? pool.back : 0,
                    layer_sampling(program, LayerShaderAbi::back_sampler, command.sampling));
                if (program.location(LayerShaderAbi::back_sampler) >= 0) {
                    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                       static_cast<GLsizei>(list.width), static_cast<GLsizei>(list.height));
                    gl_check("snapshot actual layer background");
                }
                bind_image(LayerShaderAbi::fore_unit, command.image ? objects.textures[images.at(command.image.get())] : pool.white,
                    layer_sampling(program, LayerShaderAbi::fore_sampler, command.sampling));
                const auto mask_texture = command.ordinary_mask
                    ? objects.textures[images.size() + masks.size() + ordinary_masks.at(command.ordinary_mask.get()).first]
                    : command.rule_transition ? objects.textures[images.size() + masks.at(command.rule_transition->mask.get()).first] : pool.white;
                bind_image(LayerShaderAbi::mask_unit, mask_texture, Sampling::linear);
                if (mask_texture) {
                    program.each_location(LayerShaderAbi::mask_sampler, [&](GLint location, GLsizei) {
                        glUniform1i(location, LayerShaderAbi::mask_unit);
                    });
                    // No mask is full coverage. Reset engine-owned values on
                    // every draw so a reused program cannot retain a prior mask.
                    const int vague = command.rule_transition ? int(command.rule_transition->vague)
                        : command.ordinary_mask ? command.style.mask_vague : 0;
                    const int step = command.rule_transition ? command.rule_transition->step
                        : command.ordinary_mask ? command.style.mask_step : 255;
                    if (vague >= 0) {
                        program.each_location(LayerShaderAbi::mask_vague, [&](GLint location, GLsizei) {
                            glUniform1f(location, float(vague) / 255.f);
                        });
                        program.each_location(LayerShaderAbi::mask_step, [&](GLint location, GLsizei) {
                            glUniform1f(location, float(step) / 255.f);
                        });
                    }
                }
                program.each_location(LayerShaderAbi::back_sampler, [&](GLint location, GLsizei) {
                    glUniform1i(location, LayerShaderAbi::back_unit);
                });
                program.each_location(LayerShaderAbi::fore_sampler, [&](GLint location, GLsizei) {
                    glUniform1i(location, LayerShaderAbi::fore_unit);
                });
                program.each_location(LayerShaderAbi::alpha, [&](GLint location, GLsizei) {
                    glUniform1f(location, static_cast<GLfloat>(command.tint.a));
                });
                program.each_location(LayerShaderAbi::color_multiply, [&](GLint location, GLsizei) {
                    glUniform3f(location, static_cast<GLfloat>(command.tint.r),
                                static_cast<GLfloat>(command.tint.g), static_cast<GLfloat>(command.tint.b));
                });
                // User floats belong to the linked program. Only supplied
                // prefixes are written; absent entries and array tails persist.
                for (const auto& constant : binding.constants) {
                    const auto uniform = program.uniforms.find(constant.name);
                    if (uniform == program.uniforms.end()) continue;
                    const auto width = uniform->second.constant_width();
                    const auto supplied = static_cast<GLsizei>(constant.values.size() / width);
                    for (const auto& [location, count] : uniform->second.locations) {
                        if (width == 4) glUniform4fv(location, std::min(count, supplied), constant.values.data());
                        else glUniform1fv(location, std::min(count, supplied), constant.values.data());
                    }
                }
                for (std::size_t i = 0; i < binding.textures.size(); ++i) {
                    const auto& texture = binding.textures[i];
                    const auto unit = LayerShaderAbi::first_user_unit + static_cast<unsigned>(i);
                    bind_image(unit, objects.textures[images.at(texture.image.get())], layer_sampling(program, texture.name, command.sampling));
                    program.each_location(texture.name, [&](GLint location, GLsizei) {
                        glUniform1i(location, static_cast<GLint>(unit));
                    });
                }
                if (pool.transparent) {
                    // Rev3139 samples transparent black for an unbound user resource.
                    // Assign the sampler every draw so it cannot retain a previous layer's texture.
                    const auto unit = LayerShaderAbi::first_user_unit + static_cast<unsigned>(binding.textures.size());
                    bool assigned = false;
                    for (const auto& [name, uniform] : program.uniforms) {
                        if (!unbound_user_sampler(name, uniform, binding)) continue;
                        if (!assigned) bind_image(unit, pool.transparent, Sampling::nearest);
                        assigned = true;
                        program.each_location(name, [&](GLint location, GLsizei) {
                            glUniform1i(location, static_cast<GLint>(unit));
                        });
                    }
                }
            } else {
                glUseProgram(impl_->program);
                glUniform1i(impl_->target_format, static_cast<GLint>(raw_format));
                glUniform1i(impl_->target_back, 3);
                glUniform2f(impl_->target_size, static_cast<GLfloat>(list.width), static_cast<GLfloat>(list.height));
                if (raw_format == 2) {
                    glDisable(GL_BLEND);
                    bind_image(3, pool.back, Sampling::nearest);
                    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                        static_cast<GLsizei>(list.width), static_cast<GLsizei>(list.height));
                    gl_check("snapshot raw2 target before ordinary draw");
                } else if (raw_format == 1) {
                    glEnable(GL_BLEND);
                    switch (command.style.mode) {
                    case LayerBlendMode::additive: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                    case LayerBlendMode::multiply: glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_SRC_ALPHA, GL_ONE); break;
                    case LayerBlendMode::screen: glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                    default: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE); break;
                    }
                } else switch (command.style.mode) {
                case LayerBlendMode::additive: glBlendFuncSeparate(GL_ONE, GL_ONE, GL_SRC_ALPHA, GL_ONE); break;
                case LayerBlendMode::multiply: glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_ONE, GL_ONE); break;
                case LayerBlendMode::screen: glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE, GL_ONE, GL_ONE); break;
                default: glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;
                }
                glUniform1i(impl_->blend_mode, static_cast<GLint>(command.style.mode));
                glUniform1i(impl_->negative_color,command.style.negative);
                glUniform1i(impl_->grayscale_color,command.style.grayscale);
                glUniform1i(impl_->rgbx_padding, command.image && command.image->texture_alpha == TextureAlphaRole::rgbx_padding);
                bind_image(0, command.image ? objects.textures[images.at(command.image.get())] : 0, command.sampling);
                glUniform1i(impl_->sampler, 0);
                glUniform1i(impl_->textured, command.image ? 1 : 0);
                glUniform1i(impl_->flip_image_y,
                    command.image && image_y_flipped[images.at(command.image.get())] ? 1 : 0);
                glUniform1i(impl_->ruled, command.rule_transition ? 1 : 0);
                glUniform1i(impl_->rule_sampler, 1);
                glUniform1i(impl_->masked, command.ordinary_mask ? 1 : 0);
                glUniform1i(impl_->ordinary_mask_sampler, 2);
                glUniform2f(impl_->ordinary_mask_params, float(command.style.mask_vague) / 255.f,
                    float(command.style.mask_step) / 255.f);
                bind_image(2, command.ordinary_mask
                    ? objects.textures[images.size() + masks.size() + ordinary_masks.at(command.ordinary_mask.get()).first] : 0,
                    Sampling::linear);
                if (command.rule_transition) {
                    const auto& rule = *command.rule_transition;
                    bind_image(1, objects.textures[images.size() + masks.at(rule.mask.get()).first], Sampling::linear);
                    glUniform2f(impl_->rule_params, static_cast<GLfloat>(rule.vague) / 255.0f,
                                static_cast<GLfloat>(rule.step) / 255.0f);
                }
                glUniform4f(impl_->tint, static_cast<GLfloat>(command.tint.r), static_cast<GLfloat>(command.tint.g),
                            static_cast<GLfloat>(command.tint.b), static_cast<GLfloat>(command.tint.a));
            }
            std::array<GLfloat, 48> vertices{};
            const std::size_t stride = command.shader ? 8 : 4;
            const std::array<unsigned, 6> corners{0, 1, 2, 0, 2, 3};
            for (std::size_t i = 0; i < corners.size(); ++i) {
                const auto corner = corners[i];
                const bool right = corner == 1 || corner == 2;
                const bool bottom = corner >= 2;
                const double x = r.x + (right ? r.width : 0), y = r.y + (bottom ? r.height : 0);
                const double frame_x = (t.a*x+t.c*y+t.tx)/list.width;
                const double frame_y = (t.b*x+t.d*y+t.ty)/list.height;
                vertices[i*stride] = static_cast<GLfloat>(2*frame_x - 1);
                vertices[i*stride+1] = static_cast<GLfloat>(1 - 2*frame_y);
                if (command.shader) {
                    vertices[i*stride+2] = 0;
                    vertices[i*stride+3] = 1;
                    vertices[i*stride+4] = static_cast<GLfloat>(frame_x);
                    vertices[i*stride+5] = static_cast<GLfloat>(1 - frame_y);
                }
                vertices[i*stride+stride-2] = static_cast<GLfloat>(right ? u1 : u0);
                vertices[i*stride+stride-1] = static_cast<GLfloat>(bottom ? v1 : v0);
            }
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);
            if (command.shader) {
                glEnableVertexAttribArray(2);
                glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(GLfloat), nullptr);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(GLfloat), reinterpret_cast<const void*>(4 * sizeof(GLfloat)));
                glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(GLfloat), reinterpret_cast<const void*>(6 * sizeof(GLfloat)));
            } else {
                glDisableVertexAttribArray(2);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
            }
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(stride * 6 * sizeof(GLfloat)), vertices.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, 6);
#ifndef NDEBUG
            gl_check("draw renderer quad");
#endif
        }
        gl_check("draw renderer frame");
        const auto draw_end=Clock::now();
        const auto ms=[](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
        if (is_intermediate) {
            const GLuint rendered=output==FrameOutput::transition
                ? impl_->copy_backing_texture(pool.target,list.width,list.height,true) : pool.take_target(*impl_->texture_pool);
            *out_backing = impl_->texture_pool->wrap_gl(rendered, list.width, list.height, false);
            stats.last_prepare_ms=ms(started,prepare_end);
            stats.last_upload_ms=ms(prepare_end,upload_end);
            stats.last_draw_ms=ms(upload_end,draw_end);
            stats.last_readback_ms=0;
            stats.last_flip_ms=0;
        } else if (output == FrameOutput::window) {
            stats.last_prepare_ms=ms(started,prepare_end);
            stats.last_upload_ms=ms(prepare_end,upload_end);
            stats.last_draw_ms=ms(upload_end,draw_end);
            stats.last_readback_ms=0;
            stats.last_flip_ms=0;
        } else {
            const std::size_t stride = std::size_t(list.width) * 4, bytes = stride * list.height;
            if (impl_->read_buffer.size() != bytes) impl_->read_buffer.resize(bytes);
            glReadPixels(0, 0, static_cast<GLsizei>(list.width), static_cast<GLsizei>(list.height),
                         GL_RGBA, GL_UNSIGNED_BYTE, impl_->read_buffer.data());
            gl_check("read RGBA frame pixels");
            const auto read_end=Clock::now();
            for (unsigned y = 0; y < list.height; ++y)
                std::memcpy(frame.pixels.data() + y*stride, impl_->read_buffer.data() + (list.height-1-y)*stride, stride);
            stats.last_prepare_ms=ms(started,prepare_end);
            stats.last_upload_ms=ms(prepare_end,upload_end);
            stats.last_draw_ms=ms(upload_end,draw_end);
            stats.last_readback_ms=ms(draw_end,read_end);
            stats.last_flip_ms=ms(read_end,Clock::now());
        }
    }
    current.finish();
    ++impl_->scene_stats.frames;
    return frame;
}
} // namespace selenis
