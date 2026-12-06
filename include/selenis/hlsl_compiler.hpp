// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "layer_shaders.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace selenis {

struct HlslCompilerLimits {
    std::size_t max_source_bytes = 256 * 1024;
    std::size_t max_preprocessed_bytes = 512 * 1024;
    std::size_t max_spirv_words = 128 * 1024; // combined vertex and fragment
    std::size_t max_spirv_ids = 65536;
    std::size_t max_output_bytes = 512 * 1024; // combined translated stages
    std::size_t max_reflection_entries = 128;
    std::size_t max_uniform_values = 4096;
    std::size_t max_nesting = 64;
    std::uint32_t max_compile_milliseconds = 10000; // checked between phases
};

enum class HlslUniformType { scalar, color_multiply, sampler2d, packed_float4_array };
enum class HlslSamplerFilter { draw, nearest, linear };

struct HlslUniformBinding {
    std::string name; // logical lyprop name, e.g. alpha or textureFore
    std::string uniform; // actual GLES location; one logical name can bind both stages
    HlslUniformType type = HlslUniformType::scalar;
    std::size_t count = 1;
    HlslSamplerFilter filter = HlslSamplerFilter::draw;
};

struct HlslCompilation {
    // Empty vertex means the original Bridge common layer vertex stage.
    std::string vertex;
    std::string fragment;
    std::vector<HlslUniformBinding> uniforms;
    std::size_t spirv_words = 0;
    // Selected source entry: FX pass name, or ps/main in that bounded order.
    std::string fragment_entry;
};

// False in builds without the pinned, in-process compiler dependencies.
bool hlsl_compiler_available() noexcept;
HlslCompilation compile_layer_hlsl(const LayerShaderSource&, HlslCompilerLimits = {});

} // namespace selenis
