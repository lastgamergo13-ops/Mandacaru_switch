// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <regex>
#include <set>
#include <string>
#include <vector>
#include <spirv_cross/spirv_glsl.hpp>
#include <common.h>
#include "spirv_to_glsl.h"

namespace skyline::gpu::gl {
    namespace {
        /**
         * @brief Gives the resources of a kind the next bindings of that kind, keeping the order of their original bindings
         */
        void Rebind(spirv_cross::CompilerGLSL &compiler, const spirv_cross::SmallVector<spirv_cross::Resource> &resources, u32 &counter, const std::string &prefix, bool renameTypes, std::vector<GlUniformBufferBinding> *uniformBuffers = nullptr) {
            std::set<uint32_t> renamedTypes;
            auto rename{[&](uint32_t id) {
                const std::string &name{compiler.get_name(id)};
                if (!name.empty())
                    compiler.set_name(id, prefix + name);
            }};

            std::vector<const spirv_cross::Resource *> sorted;
            for (const auto &resource : resources)
                sorted.push_back(&resource);

            std::ranges::sort(sorted, [&](const auto *a, const auto *b) {
                return compiler.get_decoration(a->id, spv::DecorationBinding) < compiler.get_decoration(b->id, spv::DecorationBinding);
            });

            for (const auto *resource : sorted) {
                compiler.unset_decoration(resource->id, spv::DecorationDescriptorSet);
                // An array takes a binding for every element (an array of samplers uses consecutive texture units)
                u32 arraySize{1};
                for (u32 dimension : compiler.get_type(resource->type_id).array)
                    arraySize *= std::max<u32>(dimension, 1);
                u32 binding{counter};
                counter += arraySize;
                compiler.set_decoration(resource->id, spv::DecorationBinding, binding);

                if (uniformBuffers) {
                    // The variable of a constant buffer is named "c<index>_<type>_<bits>" by the shader compiler (see DefineConstBuffers)
                    const std::string &name{compiler.get_name(resource->id)};
                    if (name.size() > 1 && name[0] == 'c' && name[1] >= '0' && name[1] <= '9') {
                        u32 index{};
                        for (size_t i{1}; i < name.size() && name[i] >= '0' && name[i] <= '9'; i++)
                            index = index * 10 + static_cast<u32>(name[i] - '0');
                        uniformBuffers->push_back({index, binding});
                    }
                }

                rename(resource->id);
                if (renameTypes && renamedTypes.insert(resource->base_type_id).second)
                    rename(resource->base_type_id);
            }
        }
    }

    std::string ConvertSpirvToGlslEs(const std::vector<u32> &spirv, Shader::Backend::Bindings &bindings, std::vector<GlUniformBufferBinding> *uniformBuffers, u32 stage) {
        try {
            spirv_cross::CompilerGLSL compiler{spirv.data(), spirv.size()};

            spirv_cross::CompilerGLSL::Options options;
            options.version = 320;
            options.es = true;
            options.vulkan_semantics = false; // gl_VertexID instead of gl_VertexIndex and the bindings of OpenGL
            options.separate_shader_objects = true;
            options.enable_420pack_extension = false; // Bindings in the shader are part of OpenGL ES 3.1
            options.force_flattened_io_blocks = false;
            options.vertex.fixup_clipspace = false;
            options.vertex.flip_vert_y = false;
            options.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
            options.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
            compiler.set_common_options(options);

            // Vulkan shaders have images and samplers combined already (the compiler makes combined image samplers), a shader with them separated would need build_combined_image_samplers()
            auto resources{compiler.get_shader_resources()};
            std::string prefix{"s" + std::to_string(stage) + "_"};
            Rebind(compiler, resources.uniform_buffers, bindings.uniform_buffer, prefix, true, uniformBuffers);
            Rebind(compiler, resources.storage_buffers, bindings.storage_buffer, prefix, true);
            Rebind(compiler, resources.sampled_images, bindings.texture, prefix, false);
            Rebind(compiler, resources.storage_images, bindings.image, prefix, false);

            // The interpolation qualifiers of the floating point varyings have to be the same in the stages that are linked, and the guest gives them to the fragment shader only: they are left out of the floating
            // point ones (the integer ones have to be flat, the compiler already makes them so in both stages)
            static const std::regex Interpolation{R"(\b(?:flat|noperspective|smooth|centroid|sample)\s+((?:in|out)\s+(?:(?:highp|mediump|lowp)\s+)?(?:float|vec[234])\b))"};
            std::string glsl{compiler.compile()};
            std::string previous;
            while (previous != glsl) { // A varying can have two of them (centroid flat)
                previous = glsl;
                glsl = std::regex_replace(previous, Interpolation, "$1");
            }
            return glsl;
        } catch (const spirv_cross::CompilerError &e) {
            throw exception("SPIRV-Cross failed: {}", e.what());
        }
    }
}
