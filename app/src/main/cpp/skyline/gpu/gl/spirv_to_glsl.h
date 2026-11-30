// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <string>
#include <vector>
#include <shader_compiler/backend/bindings.h>
#include <common.h>

namespace skyline::gpu::gl {
    /**
     * @brief Which guest constant buffer a uniform block of the GLSL ES is: the shader compiler names the variable of a constant buffer "c<index>_<type>_<bits>"
     */
    struct GlUniformBufferBinding {
        u32 constantBuffer; //!< The index of the constant buffer of the guest (the shader stage it belongs to is known by the caller)
        u32 binding; //!< The binding of the uniform block in the GLSL ES (what glBindBufferBase takes)
    };

    /**
     * @brief Makes GLSL ES 3.20 from the SPIR-V that the shader compiler makes for Vulkan (with SPIRV-Cross), for the OpenGL ES backend (item E12 of the report)
     * @param bindings The bindings of the pipeline: SPIR-V has the bindings of all the kinds of resources in one sequence and OpenGL ES has one sequence for each kind, so the bindings of the shader are
     *        replaced with the next ones of each kind (uniform buffers, storage buffers, textures and images), in the order of the original bindings. The same counters are used for the shaders of a pipeline,
     *        one after the other, so the bindings of the stages don't overlap
     * @param stage The shader stage (the value of engine::ShaderStage): the uniform blocks, storage blocks, samplers and images are renamed with it, because the stages of a program share the names of the blocks and uniforms
     *              and the guest has its own constant buffers and textures in every stage (the same name with another binding in two stages doesn't link)
     * @param uniformBuffers If not null, the uniform blocks of the shader are appended to it (guest constant buffer -> binding)
     * @note Throws skyline::exception if SPIRV-Cross can't convert the shader
     */
    std::string ConvertSpirvToGlslEs(const std::vector<u32> &spirv, Shader::Backend::Bindings &bindings, std::vector<GlUniformBufferBinding> *uniformBuffers = nullptr, u32 stage = 0);
}
