// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/hlsl_compiler.hpp"
#include <stdexcept>
#if defined(SELENIS_HAS_HLSL) && SELENIS_HAS_HLSL
#ifndef ENABLE_HLSL
#define ENABLE_HLSL 1
#endif
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <spirv_cross/spirv_glsl.hpp>
#include <spirv-tools/optimizer.hpp>
#include <tao/pegtl.hpp>
#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace selenis {
namespace {
namespace peg = tao::pegtl;
using Clock = std::chrono::steady_clock;

HlslCompilerLimits checked(HlslCompilerLimits limits) {
    const HlslCompilerLimits ceiling;
    if (!limits.max_source_bytes || limits.max_source_bytes > ceiling.max_source_bytes
        || !limits.max_preprocessed_bytes || limits.max_preprocessed_bytes > ceiling.max_preprocessed_bytes
        || !limits.max_spirv_words || limits.max_spirv_words > ceiling.max_spirv_words
        || !limits.max_spirv_ids || limits.max_spirv_ids > ceiling.max_spirv_ids
        || !limits.max_output_bytes || limits.max_output_bytes > ceiling.max_output_bytes
        || !limits.max_reflection_entries || limits.max_reflection_entries > ceiling.max_reflection_entries
        || !limits.max_uniform_values || limits.max_uniform_values > ceiling.max_uniform_values
        || !limits.max_nesting || limits.max_nesting > ceiling.max_nesting
        || !limits.max_compile_milliseconds || limits.max_compile_milliseconds > ceiling.max_compile_milliseconds)
        throw std::invalid_argument("HLSL compiler limits outside project bounds");
    return limits;
}
struct Budget {
    HlslCompilerLimits limits;
    Clock::time_point started = Clock::now();
    std::size_t words = 0, output = 0, values = 0;
    void phase() const {
        if (Clock::now() - started > std::chrono::milliseconds(limits.max_compile_milliseconds))
            throw std::length_error("HLSL compilation exceeded elapsed phase budget");
    }
};
struct CompilerProcess {
    std::mutex mutex;
    bool ready = glslang::InitializeProcess();
    ~CompilerProcess() { if (ready) glslang::FinalizeProcess(); }
};
CompilerProcess& process() { static CompilerProcess value; return value; }
std::string lower(std::string text) {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}
void identifier(std::string_view name) {
    const auto initial = [](char c) { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    if (name.empty() || name.size() > 128 || !initial(name.front())
        || !std::all_of(name.begin() + 1, name.end(), [&](char c) { return initial(c) || (c >= '0' && c <= '9'); }))
        throw std::invalid_argument("HLSL reflection requires a bounded ASCII identifier");
}
std::string diagnostic(const char* message) {
    if (!message) return {};
    std::size_t length = 0;
    while (length < 2048 && message[length]) ++length;
    return {message, length};
}
struct MissingEntry : std::invalid_argument {
    explicit MissingEntry(const std::string& entry)
        : std::invalid_argument("HLSL source entry point not found: " + entry) {}
};

// Only the legacy effects envelope is lowered. PEGTL handles its lexical
// boundaries; function expressions and statements go unchanged to glslang.
struct Sampler {
    std::string name, texture;
    HlslSamplerFilter filter = HlslSamplerFilter::draw;
    std::map<std::string, std::string> states;
};
struct Replacement { std::size_t begin, end; std::string text; };
struct Envelope {
    std::string code, vertex_entry, fragment_entry = "ps";
    std::set<std::string> textures;
    std::map<std::string, Sampler> samplers;
    std::map<unsigned, Sampler> pass_samplers;
    std::vector<Replacement> replacements;
    Sampler current_sampler;
    std::string field, value, profile, entry;
    int field_index = -1;
    std::set<std::string> pass_fields;
    bool technique = false;
    std::size_t depth = 0, maximum_depth = 64;
    void sampler_field(Sampler& target) {
        const auto key = lower(field), data = lower(value);
        if (!target.states.emplace(key, data).second)
            throw std::invalid_argument("duplicate HLSL sampler state");
        if (key == "texture") { identifier(value); target.texture = value; }
        else if ((key == "minfilter" || key == "magfilter") && (data == "linear" || data == "point")) {}
        else if ((key == "addressu" || key == "addressv") && data == "clamp") {}
        else throw std::invalid_argument("unsupported HLSL sampler state: " + field);
    }
    static void sampler_filter(Sampler& target) {
        const auto min = target.states.find("minfilter"), mag = target.states.find("magfilter");
        if ((min == target.states.end()) != (mag == target.states.end())
            || (min != target.states.end() && min->second != mag->second))
            throw std::invalid_argument("HLSL sampler requires equal paired min/mag filters");
        if (min != target.states.end()) target.filter = min->second == "linear"
            ? HlslSamplerFilter::linear : HlslSamplerFilter::nearest;
    }
    void sampler_done() {
        if (current_sampler.texture.empty()) throw std::invalid_argument("HLSL sampler requires an explicit texture association");
        sampler_filter(current_sampler);
        if (samplers.size() >= 32 || !samplers.emplace(current_sampler.name, current_sampler).second)
            throw std::invalid_argument("duplicate or excessive HLSL sampler declaration");
    }
    void pass_field() {
        const auto key = lower(field), data = lower(value);
        if (field_index >= 0) {
            sampler_field(pass_samplers[static_cast<unsigned>(field_index)]);
            return;
        }
        if (!pass_fields.insert(key).second) throw std::invalid_argument("duplicate HLSL effect pass state");
        if (key == "vertexshader" || key == "pixelshader") {
            if (entry.empty() || (key == "vertexshader" && profile != "vs_2_0" && profile != "vs_3_0")
                || (key == "pixelshader" && profile != "ps_2_0" && profile != "ps_3_0"))
                throw std::invalid_argument("unsupported HLSL effect entry/profile");
            if (key == "vertexshader") vertex_entry = entry; else fragment_entry = entry;
        } else if (key == "alphablendenable" && data == "false") {
            throw std::invalid_argument("HLSL AlphaBlendEnable=false requires an unsupported GLES overwrite-state consumer");
        } else if ((key == "cullmode" && data == "none") || (key == "zenable" && data == "false")
                   || (key == "alphablendenable" && data == "true")) {}
        else throw std::invalid_argument("unsupported HLSL effect pass state: " + field);
    }
    void apply_pass_samplers() {
        std::set<std::string> assigned;
        for (const auto& item : pass_samplers) {
            const auto& override = item.second;
            if (override.texture.empty() || !textures.count(override.texture))
                throw std::invalid_argument("indexed HLSL sampler requires a declared texture association");
            if (!assigned.insert(override.texture).second)
                throw std::invalid_argument("indexed HLSL samplers require distinct texture associations");
            bool matched = false;
            for (auto& sampler : samplers) if (sampler.second.texture == override.texture) {
                matched = true;
                for (const auto& state : override.states) sampler.second.states[state.first] = state.second;
                sampler_filter(sampler.second);
            }
            if (!matched) throw std::invalid_argument("indexed HLSL texture has no associated legacy sampler");
        }
    }
};
namespace fx {
struct id : peg::seq<peg::sor<peg::ascii::alpha, peg::one<'_'>>,
    peg::star<peg::sor<peg::ascii::alnum, peg::one<'_'>>>> {};
template<class Keyword> struct keyword : peg::seq<Keyword, peg::not_at<peg::sor<peg::ascii::alnum, peg::one<'_'>>>> {};
struct line_comment : peg::seq<TAO_PEGTL_STRING("//"), peg::until<peg::eolf>> {};
struct block_comment : peg::if_must<TAO_PEGTL_STRING("/*"), peg::until<TAO_PEGTL_STRING("*/")>> {};
struct ws : peg::star<peg::sor<peg::ascii::space, line_comment, block_comment>> {};
struct quote : peg::if_must<peg::one<'"'>,
    peg::star<peg::sor<peg::seq<peg::one<'\\'>, peg::any>, peg::not_one<'"', '\\'>>>, peg::one<'"'>> {};
struct group;
struct atom : peg::sor<line_comment, block_comment, quote, group, peg::not_one<'{','}','(',')','[',']'>> {};
struct group : peg::sor<peg::if_must<peg::one<'{'>, peg::star<atom>, peg::one<'}'>>,
    peg::if_must<peg::one<'('>, peg::star<atom>, peg::one<')'>>,
    peg::if_must<peg::one<'['>, peg::star<atom>, peg::one<']'>>> {};
struct texture_name : id {};
struct sampler_name : id {};
struct field : id {};
struct value : id {};
struct texture_value : id {};
struct texture_kw : keyword<TAO_PEGTL_STRING("texture")> {};
struct sampler_kw : keyword<TAO_PEGTL_STRING("sampler")> {};
struct technique_kw : keyword<TAO_PEGTL_STRING("technique")> {};
struct texture : peg::if_must<peg::at<texture_kw>, texture_kw, ws, texture_name, ws, peg::one<';'>> {};
struct sampler_field : peg::seq<field, ws, peg::one<'='>, ws,
    peg::sor<peg::seq<peg::one<'<'>, ws, texture_value, ws, peg::one<'>'>>, value>, ws, peg::one<';'>, ws> {};
struct sampler : peg::if_must<peg::at<sampler_kw>, sampler_kw, ws, sampler_name, ws, peg::one<'='>, ws,
    keyword<TAO_PEGTL_STRING("sampler_state")>, ws, peg::one<'{'>, ws, peg::star<sampler_field>,
    peg::one<'}'>, ws, peg::one<';'>> {};
struct profile : id {};
struct entry : id {};
struct field_index : peg::plus<peg::ascii::digit> {};
struct compiled : peg::seq<keyword<TAO_PEGTL_STRING("compile")>, ws, profile, ws, entry,
    ws, peg::one<'('>, ws, peg::one<')'>> {};
struct pass_field : peg::seq<field, ws,
    peg::opt<peg::seq<peg::one<'['>, ws, field_index, ws, peg::one<']'>, ws>>,
    peg::one<'='>, ws, peg::sor<compiled,
        peg::seq<peg::one<'('>, ws, texture_value, ws, peg::one<')'>>, value>, ws, peg::one<';'>, ws> {};
struct technique : peg::if_must<peg::at<technique_kw>, technique_kw, ws, id, ws, peg::one<'{'>, ws,
    keyword<TAO_PEGTL_STRING("pass")>, ws, id, ws, peg::one<'{'>, ws, peg::star<pass_field>,
    peg::one<'}'>, ws, peg::one<'}'>, peg::opt<peg::one<';'>>> {};
} // namespace fx
template<class Rule> struct FxAction : peg::nothing<Rule> {};
template<> struct FxAction<fx::texture_name> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        identifier(in.string_view());
        if (state.textures.size() >= 32 || !state.textures.emplace(in.string()).second)
            throw std::invalid_argument("duplicate or excessive HLSL texture declaration");
    }
};
template<> struct FxAction<fx::sampler_name> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        identifier(in.string_view()); state.current_sampler = {}; state.current_sampler.name = in.string();
    }
};
template<> struct FxAction<fx::field> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        state.field = in.string(); state.value.clear(); state.profile.clear(); state.entry.clear(); state.field_index = -1;
    }
};
template<> struct FxAction<fx::value> {
    template<class Input> static void apply(const Input& in, Envelope& state) { state.value = in.string(); }
};
template<> struct FxAction<fx::texture_value> : FxAction<fx::value> {};
template<> struct FxAction<fx::profile> {
    template<class Input> static void apply(const Input& in, Envelope& state) { state.profile = lower(in.string()); }
};
template<> struct FxAction<fx::entry> {
    template<class Input> static void apply(const Input& in, Envelope& state) { identifier(in.string_view()); state.entry = in.string(); }
};
template<> struct FxAction<fx::field_index> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        unsigned index = 0;
        for (char c : in.string_view()) {
            index = index * 10 + static_cast<unsigned>(c - '0');
            if (index >= 32) throw std::invalid_argument("HLSL effect sampler index exceeds supported slots");
        }
        state.field_index = static_cast<int>(index);
    }
};
template<> struct FxAction<fx::sampler_field> {
    template<class Input> static void apply(const Input&, Envelope& state) { state.sampler_field(state.current_sampler); }
};
template<> struct FxAction<fx::pass_field> {
    template<class Input> static void apply(const Input&, Envelope& state) { state.pass_field(); }
};
template<> struct FxAction<fx::texture> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        state.replacements.push_back({in.position().byte, in.position().byte + in.size(), ""});
    }
};
template<> struct FxAction<fx::sampler> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        state.sampler_done();
        state.replacements.push_back({in.position().byte, in.position().byte + in.size(),
            "sampler2D " + state.current_sampler.name + ";"});
    }
};
template<> struct FxAction<fx::technique> {
    template<class Input> static void apply(const Input& in, Envelope& state) {
        if (state.technique || !state.pass_fields.count("vertexshader") || !state.pass_fields.count("pixelshader"))
            throw std::invalid_argument("HLSL effect requires one complete technique/pass");
        state.technique = true;
        state.replacements.push_back({in.position().byte, in.position().byte + in.size(), ""});
    }
};
template<class Rule> struct FxControl : peg::normal<Rule> {};
template<> struct FxControl<fx::group> : peg::normal<fx::group> {
    template<class Input> static void start(const Input&, Envelope& state) {
        if (++state.depth > state.maximum_depth) throw std::length_error("HLSL source nesting exceeds budget");
    }
    template<class Input> static void success(const Input&, Envelope& state) { --state.depth; }
    template<class Input> static void failure(const Input&, Envelope& state) { --state.depth; }
};
Envelope envelope(const std::string& source, const HlslCompilerLimits& limits) {
    Envelope result; result.maximum_depth = limits.max_nesting;
    // ws is nullable; use a non-null lexical alternative in the top-level loop.
    using complete = peg::must<peg::star<peg::sor<peg::plus<peg::ascii::space>, fx::line_comment,
        fx::block_comment, fx::texture, fx::sampler, fx::technique, fx::quote, fx::group, fx::id,
        peg::not_one<'{','}','(',')','[',']'>>>, peg::eof>;
    peg::memory_input input(source, "mounted HLSL");
    try { peg::parse<complete, FxAction, FxControl>(input, result); }
    catch (const peg::parse_error& error) {
        throw std::invalid_argument("unsupported or malformed HLSL effects envelope: " + diagnostic(error.what()));
    }
    if ((!result.samplers.empty() || !result.textures.empty()) && !result.technique)
        throw std::invalid_argument("legacy HLSL resources require an explicit single effect pass");
    for (const auto& item : result.samplers) if (!result.textures.count(item.second.texture))
        throw std::invalid_argument("HLSL sampler refers to an undeclared texture");
    result.apply_pass_samplers();
    std::size_t offset = 0;
    for (const auto& replacement : result.replacements) {
        result.code.append(source, offset, replacement.begin - offset);
        result.code += replacement.text; offset = replacement.end;
    }
    result.code.append(source, offset, source.size() - offset);
    return result;
}

constexpr auto messages = static_cast<EShMessages>(EShMsgReadHlsl | EShMsgSpvRules | EShMsgVulkanRules | EShMsgHlslDX9Compatible);
void configure(glslang::TShader& shader, EShLanguage stage, const std::string& entry) {
    shader.setEntryPoint(entry.c_str()); shader.setSourceEntryPoint(entry.c_str());
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    shader.setEnvTargetHlslFunctionality1();
    shader.setHlslIoMapping(true);
    shader.setAutoMapLocations(true); shader.setAutoMapBindings(true);
}
TBuiltInResource resources() {
    auto result = *GetDefaultResources();
    result.maxTextureImageUnits = result.maxCombinedTextureImageUnits = 32;
    result.maxVertexTextureImageUnits = 0;
    result.maxFragmentUniformComponents = result.maxVertexUniformComponents = 4096;
    result.maxFragmentUniformVectors = result.maxVertexUniformVectors = 1024;
    result.maxVertexAttribs = 3;
    result.maxDrawBuffers = 1;
    result.maxVaryingFloats = result.maxVaryingComponents = 4;
    result.maxVaryingVectors = result.maxVertexOutputVectors = result.maxFragmentInputVectors = 2;
    result.maxVertexOutputComponents = result.maxFragmentInputComponents = 4;
    return result;
}
std::string preprocess(const LayerShaderSource& source, Budget& budget, const TBuiltInResource& limits) {
    glslang::TShader shader(EShLangFragment);
    configure(shader, EShLangFragment, "ps");
    const char* bytes = source.fragment.data(); const int length = static_cast<int>(source.fragment.size());
    shader.setStringsWithLengths(&bytes, &length, 1);
    glslang::TShader::ForbidIncluder includer;
    std::string output;
    if (!shader.preprocess(&limits, 100, ENoProfile, false, false, messages, &output, includer))
        throw std::invalid_argument("HLSL preprocessing rejected: " + diagnostic(shader.getInfoLog()));
    budget.phase();
    if (output.size() > budget.limits.max_preprocessed_bytes)
        throw std::length_error("HLSL preprocessed source exceeds byte budget");
    return output;
}
bool float_type(const spirv_cross::SPIRType& type, unsigned components) {
    return type.basetype == spirv_cross::SPIRType::Float && type.width == 32 && type.vecsize == components && type.columns == 1;
}
std::size_t array_count(const spirv_cross::SPIRType& type, const HlslCompilerLimits& limits) {
    if (type.array.empty()) return 1;
    if (type.array.size() != 1 || type.array_size_literal.size() != 1 || !type.array_size_literal[0]
        || !type.array[0] || type.array[0] > limits.max_uniform_values)
        throw std::invalid_argument("HLSL uniform requires a bounded literal array");
    return type.array[0];
}
std::string semantic(spirv_cross::CompilerGLSL& compiler, const spirv_cross::Resource& resource) {
    return lower(compiler.get_decoration_string(resource.id, spv::DecorationHlslSemanticGOOGLE));
}
void stage_interface(spirv_cross::CompilerGLSL& compiler, const spirv_cross::ShaderResources& reflected, bool vertex) {
    compiler.update_active_builtins();
    for (const auto& builtin : reflected.builtin_inputs)
        if (compiler.has_active_builtin(builtin.builtin, spv::StorageClassInput))
            throw std::invalid_argument("HLSL active system input has no Bridge producer");
    for (const auto& builtin : reflected.builtin_outputs) {
        if (!compiler.has_active_builtin(builtin.builtin, spv::StorageClassOutput)) continue;
        if (!vertex || builtin.builtin != spv::BuiltInPosition || !float_type(compiler.get_type(builtin.value_type_id), 4))
            throw std::invalid_argument("HLSL active system output is unsupported");
    }
    std::set<std::string> inputs, outputs;
    for (const auto& input : reflected.stage_inputs) {
        const auto key = semantic(compiler, input);
        const auto& type = compiler.get_type(input.type_id);
        std::string name;
        if (vertex && key == "position" && float_type(type, 4)) name = LayerShaderAbi::position;
        else if ((key == "texcoord0" || key == "texcoord") && float_type(type, 2))
            name = vertex ? LayerShaderAbi::back_coord : LayerShaderAbi::back_varying;
        else if (key == "texcoord1" && float_type(type, 2)) name = vertex ? LayerShaderAbi::fore_coord : LayerShaderAbi::fore_varying;
        if (name.empty() || !type.array.empty() || !inputs.insert(name).second
            || compiler.has_decoration(input.id, spv::DecorationFlat) || compiler.has_decoration(input.id, spv::DecorationNoPerspective))
            throw std::invalid_argument("HLSL active input differs from the provided POSITION/TEXCOORD ABI");
        compiler.set_name(input.id, name);
        compiler.unset_decoration(input.id, spv::DecorationLocation);
    }
    if (!vertex && reflected.stage_outputs.size() != 1)
        throw std::invalid_argument("HLSL fragment requires one RGBA output");
    for (const auto& output : reflected.stage_outputs) {
        const auto key = semantic(compiler, output);
        const auto& type = compiler.get_type(output.type_id);
        std::string name;
        if (vertex && (key == "texcoord0" || key == "texcoord") && float_type(type, 2)) name = LayerShaderAbi::back_varying;
        else if (vertex && key == "texcoord1" && float_type(type, 2)) name = LayerShaderAbi::fore_varying;
        else if (!vertex && (key == "color0" || key == "color" || key == "sv_target0" || key == "sv_target") && float_type(type, 4)) name = "selenis_hlsl_output";
        if (name.empty() || !type.array.empty() || !outputs.insert(name).second)
            throw std::invalid_argument("HLSL active output differs from the layer RGBA/TEXCOORD ABI");
        // The accepted single COLOR0 target is the GLES1.00 single-output ABI.
        compiler.set_name(output.id, vertex ? name : "gl_FragColor");
        if (vertex) compiler.unset_decoration(output.id, spv::DecorationLocation);
        else compiler.set_remapped_variable_state(output.id, true);
    }
    if (vertex && !compiler.has_active_builtin(spv::BuiltInPosition, spv::StorageClassOutput))
        throw std::invalid_argument("HLSL vertex does not produce position");
}
void add_binding(HlslCompilation& result, HlslUniformBinding binding, Budget& budget) {
    identifier(binding.name);
    const auto found = std::find_if(result.uniforms.begin(), result.uniforms.end(), [&](const auto& prior) { return prior.name == binding.name; });
    if (found != result.uniforms.end()) {
        if (found->type != binding.type || found->count != binding.count || found->filter != binding.filter)
            throw std::invalid_argument("HLSL stages disagree on a logical uniform binding");
        if (std::any_of(result.uniforms.begin(), result.uniforms.end(), [&](const auto& prior) {
            return prior.name == binding.name && prior.uniform == binding.uniform;
        })) return;
    }
    if (result.uniforms.size() == budget.limits.max_reflection_entries)
        throw std::length_error("HLSL reflection exceeds entry budget");
    if (binding.type != HlslUniformType::sampler2d) {
        const std::size_t width = binding.type == HlslUniformType::packed_float4_array ? 4
            : binding.type == HlslUniformType::color_multiply ? 3 : 1;
        const auto count = binding.count * width;
        if (count > budget.limits.max_uniform_values - budget.values)
            throw std::length_error("HLSL uniform values exceed reflection budget");
        budget.values += count;
    }
    result.uniforms.push_back(std::move(binding));
}
void uniform_buffers(spirv_cross::CompilerGLSL& compiler, const spirv_cross::ShaderResources& reflected,
    bool vertex, HlslCompilation& result, Budget& budget) {
    if (reflected.uniform_buffers.size() > budget.limits.max_reflection_entries)
        throw std::length_error("HLSL buffer reflection exceeds budget");
    for (const auto& buffer : reflected.uniform_buffers) {
        const auto& type = compiler.get_type(buffer.base_type_id);
        if (!compiler.get_type(buffer.type_id).array.empty() || type.member_types.size() > budget.limits.max_reflection_entries)
            throw std::length_error("HLSL buffer shape exceeds reflection budget");
        // HLSL can declare distinct buffers with the same source name.
        const auto block_name = std::string(vertex ? "selenis_hlsl_vs_block_" : "selenis_hlsl_ps_block_")
            + std::to_string(buffer.id);
        if (buffer.name != "$Global") identifier(buffer.name);
        compiler.set_name(buffer.id, block_name);
        compiler.set_name(buffer.base_type_id, block_name + "_type");
        std::set<unsigned> active;
        for (const auto& range : compiler.get_active_buffer_ranges(buffer.id)) active.insert(range.index);
        for (unsigned i = 0; i < type.member_types.size(); ++i) {
            const auto logical = compiler.get_member_name(buffer.base_type_id, i);
            const auto member = "field" + std::to_string(i);
            compiler.set_member_name(buffer.base_type_id, i, member);
            if (!active.count(i)) continue;
            const auto& field = compiler.get_type(type.member_types[i]);
            const bool color = logical == LayerShaderAbi::color_multiply;
            const bool packed = !color && !field.array.empty() && float_type(field, 4);
            if (!packed && (!float_type(field, color ? 3 : 1) || (color && !field.array.empty())))
                throw std::invalid_argument("HLSL active uniform requires scalar float/array, float4 array or colorMultiply float3: " + logical);
            const auto count = array_count(field, budget.limits);
            if ((logical == LayerShaderAbi::alpha || logical == LayerShaderAbi::mask_vague || logical == LayerShaderAbi::mask_step) && !field.array.empty())
                throw std::invalid_argument("HLSL built-in scalar cannot be an array");
            if (logical == LayerShaderAbi::fore_sampler || logical == LayerShaderAbi::back_sampler || logical == LayerShaderAbi::mask_sampler)
                throw std::invalid_argument("HLSL sampler name conflicts with a scalar");
            const auto binding_type = packed ? HlslUniformType::packed_float4_array
                : color ? HlslUniformType::color_multiply : HlslUniformType::scalar;
            add_binding(result, {logical, block_name + '.' + member, binding_type, count}, budget);
        }
    }
}
void samplers(spirv_cross::CompilerGLSL& compiler, const spirv_cross::ShaderResources& reflected,
    const Envelope& source, bool vertex, HlslCompilation& result, Budget& budget) {
    if (vertex && (!reflected.sampled_images.empty() || !reflected.separate_images.empty() || !reflected.separate_samplers.empty()))
        throw std::invalid_argument("HLSL vertex texture inputs have no Bridge producer");
    std::set<std::string> names;
    const auto add = [&](const spirv_cross::Resource& image, spirv_cross::VariableID id, const std::string& logical, HlslSamplerFilter filter) {
        const auto& type = compiler.get_type(image.type_id);
        if (!type.array.empty() || type.image.dim != spv::Dim2D || type.image.arrayed || type.image.ms || type.image.depth
            || !float_type(compiler.get_type(type.image.type), 1) || !names.insert(logical).second)
            throw std::invalid_argument("HLSL requires unique ordinary float sampler2D bindings");
        if (logical == LayerShaderAbi::alpha || logical == LayerShaderAbi::color_multiply
            || logical == LayerShaderAbi::mask_vague || logical == LayerShaderAbi::mask_step)
            throw std::invalid_argument("HLSL sampler name conflicts with a built-in float");
        identifier(logical);
        const auto uniform = "selenis_hlsl_sampler_" + logical;
        compiler.set_name(id, uniform);
        add_binding(result, {logical, uniform, HlslUniformType::sampler2d, 1, filter}, budget);
    };
    for (const auto& image : reflected.sampled_images) {
        const auto legacy = source.samplers.find(image.name);
        add(image, image.id, legacy == source.samplers.end() ? image.name : legacy->second.texture,
            legacy == source.samplers.end() ? HlslSamplerFilter::draw : legacy->second.filter);
    }
    compiler.build_combined_image_samplers();
    std::set<unsigned> used_images, used_samplers;
    for (const auto& combined : compiler.get_combined_image_samplers()) {
        const auto image = std::find_if(reflected.separate_images.begin(), reflected.separate_images.end(),
            [&](const auto& resource) { return resource.id == combined.image_id; });
        if (image == reflected.separate_images.end()) throw std::invalid_argument("HLSL combined sampler has no reflected texture");
        add(*image, combined.combined_id, image->name, HlslSamplerFilter::draw);
        used_images.insert(combined.image_id); used_samplers.insert(combined.sampler_id);
    }
    if (used_images.size() != reflected.separate_images.size() || used_samplers.size() != reflected.separate_samplers.size())
        throw std::invalid_argument("HLSL active texture/sampler operation has no supported GLES binding");
}
std::string compile_stage(const Envelope& source, bool vertex, const std::string& entry,
    HlslCompilation& result, Budget& budget, const TBuiltInResource& limits) {
    const auto stage = vertex ? EShLangVertex : EShLangFragment;
    glslang::TShader shader(stage);
    configure(shader, stage, entry);
    const char* bytes = source.code.data(); const int length = static_cast<int>(source.code.size());
    shader.setStringsWithLengths(&bytes, &length, 1);
    glslang::TShader::ForbidIncluder includer;
    if (!shader.parse(&limits, 100, false, messages, includer))
        throw std::invalid_argument("HLSL compilation rejected: " + diagnostic(shader.getInfoLog()));
    budget.phase();
    glslang::TProgram program; program.addShader(&shader);
    if (!program.link(messages)) throw std::invalid_argument("HLSL link rejected: " + diagnostic(program.getInfoLog()));
    budget.phase();
    // Pinned glslang 15.1 reports a missing HLSL source entry as a link warning,
    // then permits an empty stage. Retry only this library diagnostic, never
    // shader syntax, an unsupported active interface, or a malformed output.
    if (diagnostic(program.getInfoLog()).find("Entry point not found") != std::string::npos)
        throw MissingEntry(entry);
    const auto* intermediate = program.getIntermediate(stage);
    if (!intermediate) throw std::invalid_argument("HLSL compiler produced no executable stage");
    std::vector<unsigned> words;
    glslang::SpvOptions options; options.disableOptimizer = false; options.optimizeSize = true;
    spv::SpvBuildLogger logger;
    glslang::GlslangToSpv(*intermediate, words, &logger, &options);
    budget.phase();
    if (words.size() < 5 || words[0] != spv::MagicNumber || !words[3] || words[3] > budget.limits.max_spirv_ids
        || words.size() > budget.limits.max_spirv_words - budget.words)
        throw std::length_error("HLSL SPIR-V exceeds word/ID budget");
    // GLES may report every retained struct member as active. Remove dead
    // members in SPIR-V, preserving library-owned expressions and offsets.
    std::string optimization_error;
    spvtools::Optimizer optimizer(SPV_ENV_VULKAN_1_0);
    optimizer.SetMessageConsumer([&](spv_message_level_t level, const char*,
            const spv_position_t&, const char* message) {
        if (level <= SPV_MSG_ERROR && optimization_error.empty())
            optimization_error = diagnostic(message);
    });
    optimizer.RegisterPass(spvtools::CreateEliminateDeadMembersPass());
    std::vector<unsigned> compact;
    // HLSL constant buffers can pack a float3 after a scalar in the same
    // 16-byte slot. GLES uses named uniforms, not this intermediate layout.
    spvtools::ValidatorOptions validator_options;
    validator_options.SetRelaxBlockLayout(true);
    spvtools::OptimizerOptions optimizer_options;
    optimizer_options.set_validator_options(validator_options);
    if (!optimizer.Run(words.data(), words.size(), &compact, optimizer_options))
        throw std::invalid_argument("HLSL dead-member optimization rejected: " + optimization_error);
    budget.phase();
    if (compact.size() < 5 || compact[0] != spv::MagicNumber || !compact[3]
        || compact[3] > budget.limits.max_spirv_ids
        || compact.size() > budget.limits.max_spirv_words - budget.words)
        throw std::length_error("HLSL compact SPIR-V exceeds word/ID budget");
    budget.words += std::max(words.size(), compact.size());
    spirv_cross::CompilerGLSL compiler(std::move(compact));
    compiler.set_entry_point(entry, vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment);
    auto active = compiler.get_active_interface_variables();
    const auto reflected = compiler.get_shader_resources(active);
    compiler.set_enabled_interface_variables(std::move(active));
    if (!reflected.storage_buffers.empty() || !reflected.storage_images.empty() || !reflected.atomic_counters.empty()
        || !reflected.subpass_inputs.empty() || !reflected.push_constant_buffers.empty()
        || !reflected.acceleration_structures.empty() || !reflected.shader_record_buffers.empty()
        || !compiler.get_specialization_constants().empty())
        throw std::invalid_argument("HLSL active resource class has no Bridge producer");
    stage_interface(compiler, reflected, vertex);
    uniform_buffers(compiler, reflected, vertex, result, budget);
    samplers(compiler, reflected, source, vertex, result, budget);
    auto settings = compiler.get_common_options();
    settings.version = 100; settings.es = true; settings.vulkan_semantics = false;
    settings.emit_uniform_buffer_as_plain_uniforms = true;
    settings.enable_420pack_extension = false;
    settings.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
    compiler.set_common_options(settings);
    auto output = compiler.compile();
    budget.phase();
    if (output.size() > budget.limits.max_output_bytes - budget.output)
        throw std::length_error("HLSL translated GLES source exceeds byte budget");
    budget.output += output.size();
    return output;
}
} // namespace

HlslCompilation compile_layer_hlsl(const LayerShaderSource& source, HlslCompilerLimits limits) {
    Budget budget{checked(limits)};
    if (source.language != LayerShaderLanguage::hlsl || layer_shader_language(source.resource) != source.language
        || source.fragment.empty() || source.fragment.find('\0') != source.fragment.npos)
        throw std::invalid_argument("HLSL compiler requires an explicit nonempty NUL-free HLSL source descriptor");
    if (source.fragment.size() > budget.limits.max_source_bytes)
        throw std::length_error("HLSL source exceeds byte budget");
    auto& compiler = process();
    std::unique_lock<std::mutex> lock(compiler.mutex, std::try_to_lock);
    if (!lock.owns_lock()) throw std::logic_error("HLSL compiler already has an active job");
    if (!compiler.ready) throw std::runtime_error("HLSL compiler initialization failed");
    const auto resource_limits = resources();
    // Bound lexical nesting before entering the third-party preprocessor.
    Envelope guard; guard.maximum_depth = budget.limits.max_nesting;
    using lexical = peg::must<peg::star<fx::atom>, peg::eof>;
    peg::memory_input input(source.fragment, "mounted HLSL");
    try { peg::parse<lexical, peg::nothing, FxControl>(input, guard); }
    catch (const peg::parse_error&) { throw std::invalid_argument("HLSL source has malformed lexical groups"); }
    const auto prepared = envelope(preprocess(source, budget, resource_limits), budget.limits);
    budget.phase();
    HlslCompilation result;
    try {
        result.fragment_entry = prepared.fragment_entry;
        try {
            result.fragment = compile_stage(prepared, false, result.fragment_entry, result, budget, resource_limits);
        } catch (const MissingEntry&) {
            if (prepared.technique) throw;
            result.fragment_entry = "main";
            result.fragment = compile_stage(prepared, false, result.fragment_entry, result, budget, resource_limits);
        }
        if (!prepared.vertex_entry.empty())
            result.vertex = compile_stage(prepared, true, prepared.vertex_entry, result, budget, resource_limits);
    } catch (const spirv_cross::CompilerError& error) {
        throw std::invalid_argument("HLSL GLES translation rejected: " + diagnostic(error.what()));
    }
    result.spirv_words = budget.words;
    return result;
}
bool hlsl_compiler_available() noexcept { return true; }
} // namespace selenis
#else
namespace selenis {
bool hlsl_compiler_available() noexcept { return false; }
HlslCompilation compile_layer_hlsl(const LayerShaderSource&, HlslCompilerLimits) {
    throw std::invalid_argument("layer shader HLSL compiler is unavailable in this build");
}
} // namespace selenis
#endif
