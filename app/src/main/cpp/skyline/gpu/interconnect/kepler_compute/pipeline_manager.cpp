// SPDX-License-Identifier: MPL-2.0
// Copyright © 2022 Skyline Team and Contributors (https://github.com/skyline-emu/)

#include <gpu/texture/texture.h>
#include <gpu/interconnect/command_executor.h>
#include <gpu/interconnect/common/pipeline.inc>
#include <gpu/shader_manager.h>
#include <gpu/gl/gl_shader_test.h>
#include <gpu/gl/gl_draw.h>
#include <gpu/gl/spirv_to_glsl.h>
#include <gpu.h>
#include "pipeline_manager.h"

namespace skyline::gpu::interconnect::kepler_compute {
    /**
     * @brief The id that the OpenGL ES backend knows a compute pipeline by: the hash of the shader with the top bit set (the ids of the graphics pipelines are counted from 1)
     */
    static u64 GlComputePipelineId(const PackedPipelineState &packedState) {
        return 0x8000000000000000ULL | static_cast<u64>(packedState.shaderHash);
    }

    /**
     * @brief Makes the GLSL ES of a compute shader for the OpenGL ES backend, which compiles and links it, and writes to the log what the shader uses (so what the dispatch of the backend needs can be seen)
     * @note The SPIR-V is made from the same program that the Vulkan SPIR-V was made from, see the pseudo operations in the SPIR-V emitter
     */
    static void SubmitGlComputePipeline(InterconnectContext &ctx, const PackedPipelineState &packedState, Shader::IR::Program &program) {
        if (!gl::GlShaderTest::Get().IsEnabled())
            return;

        const auto &info{program.info};
        u32 imageFormatsWritten{};
        std::string images;
        for (const auto &image : info.image_descriptors) {
            imageFormatsWritten += image.is_written;
            images += fmt::format(" [format {}, type {}, {}{}{}, count {}]", static_cast<u32>(image.format), static_cast<u32>(image.type), image.is_read ? "read" : "", image.is_written ? " written" : "", image.is_integer ? " integer" : "", image.count);
        }
        u32 storageWritten{};
        for (const auto &buffer : info.storage_buffers_descriptors)
            storageWritten += buffer.is_written;

        std::vector<u32> glSpirv;
        Shader::Backend::Bindings glSpirvBindings{}, glBindings{};
        std::vector<gl::GlShaderTest::StageSource> glStages;
        try {
            std::vector<gl::GlUniformBufferBinding> glUniformBuffers;
            glSpirv = ctx.gpu.shader->EmitSpirvForGl({}, program, glSpirvBindings);
            auto source{gl::ConvertSpirvToGlslEs(glSpirv, glBindings, &glUniformBuffers, 5)};
            glStages.push_back({vk::ShaderStageFlagBits::eCompute, packedState.shaderHash, std::move(source), {}, 5, std::move(glUniformBuffers)});
        } catch (const std::exception &e) {
            gl::LogFailedSpirv(packedState.shaderHash, glSpirv, e.what());
            glStages.push_back({vk::ShaderStageFlagBits::eCompute, packedState.shaderHash, {}, e.what(), 5, {}});
        }

        LOGINF("OpenGL ES compute shader {:016X}: workgroup {}x{}x{}, shared memory {} bytes, local memory {} bytes; {} constant buffer(s), {} storage buffer(s) ({} written), {} texture(s), {} texel buffer(s), {} image(s) ({} written){}, {} image buffer(s)",
               packedState.shaderHash, program.workgroup_size[0], program.workgroup_size[1], program.workgroup_size[2], program.shared_memory_size, program.local_memory_size, info.constant_buffer_descriptors.size(),
               info.storage_buffers_descriptors.size(), storageWritten, info.texture_descriptors.size(), info.texture_buffer_descriptors.size(), info.image_descriptors.size(), imageFormatsWritten, images, info.image_buffer_descriptors.size());

        // What the dispatch needs: the storage buffers of the shader (their descriptors are in the constant buffers of the dispatch) and the alignment that the shader assumes for their addresses
        gl::GlComputeInfo computeInfo;
        computeInfo.alignment = std::max<u32>(static_cast<u32>(ctx.gpu.traits.minimumStorageBufferAlignment), 1);
        u32 storageBinding{};
        for (const auto &buffer : info.storage_buffers_descriptors) {
            if (buffer.count != 1)
                computeInfo.unsupportedResources = true;
            computeInfo.storageBuffers.push_back({storageBinding, buffer.cbuf_index, buffer.cbuf_offset, buffer.is_written});
            storageBinding += buffer.count;
        }
        if (!info.texture_buffer_descriptors.empty() || !info.image_buffer_descriptors.empty())
            computeInfo.unsupportedResources = true; // Texel buffers aren't bound by the dispatch yet
        gl::GlShaderTest::Get().SetComputeInfo(GlComputePipelineId(packedState), std::move(computeInfo));

        gl::GlShaderTest::Get().SubmitPipeline(GlComputePipelineId(packedState), std::move(glStages));
    }

    static Pipeline::ShaderStage MakePipelineShader(InterconnectContext &ctx, Textures &textures, ConstantBufferSet &constantBuffers, const PackedPipelineState &packedState, const ShaderBinary &shaderBinary) {
        ctx.gpu.shader->ResetPools();

        auto program{ctx.gpu.shader->ParseComputeShader(
            packedState.shaderHash, shaderBinary.binary, shaderBinary.baseOffset,
            packedState.bindlessTextureConstantBufferSlotSelect,
            packedState.localMemorySize, packedState.sharedMemorySize,
            packedState.dimensions,
            [&](u32 index, u32 offset) {
                return constantBuffers[index].Read<int>(ctx.executor, offset);
            }, [&](u32 index) {
                return textures.GetTextureInfo(ctx, BindlessHandle{ .raw = index }.textureIndex);
            })};

        Shader::Backend::Bindings bindings{};

        Pipeline::ShaderStage stage{ctx.gpu.shader->CompileShader({}, program, bindings, packedState.shaderHash), program.info};
        SubmitGlComputePipeline(ctx, packedState, program);
        return stage;
    }

    static Pipeline::DescriptorInfo MakePipelineDescriptorInfo(const Pipeline::ShaderStage &stage) {
        Pipeline::DescriptorInfo descriptorInfo{};
        u32 bindingIndex{};

        auto pushBindings{[&](vk::DescriptorType type, const auto &descs, u32 &count) {
            descriptorInfo.totalWriteDescCount += descs.size();

            for (u32 descIdx{}; descIdx < descs.size(); descIdx++) {
                const auto &desc{descs[descIdx]};
                count += desc.count;

                descriptorInfo.descriptorSetLayoutBindings.push_back(vk::DescriptorSetLayoutBinding{
                    .binding = bindingIndex++,
                    .descriptorType = type,
                    .descriptorCount = desc.count,
                    .stageFlags = vk::ShaderStageFlagBits::eCompute,
                });
            }
        }};

        pushBindings(vk::DescriptorType::eUniformBuffer, stage.info.constant_buffer_descriptors, descriptorInfo.totalBufferDescCount);
        pushBindings(vk::DescriptorType::eStorageBuffer, stage.info.storage_buffers_descriptors, descriptorInfo.totalBufferDescCount);

        pushBindings(vk::DescriptorType::eUniformTexelBuffer, stage.info.texture_buffer_descriptors, descriptorInfo.totalTexelBufferDescCount);
        pushBindings(vk::DescriptorType::eStorageTexelBuffer, stage.info.image_buffer_descriptors, descriptorInfo.totalTexelBufferDescCount);
        if (descriptorInfo.totalTexelBufferDescCount > 0)
            LOGW("Texel buffer descriptors are bound to a null buffer view, they are not backed by the guest yet");

        pushBindings(vk::DescriptorType::eCombinedImageSampler, stage.info.texture_descriptors, descriptorInfo.totalImageDescCount);
        pushBindings(vk::DescriptorType::eStorageImage, stage.info.image_descriptors, descriptorInfo.totalImageDescCount);
        if (stage.info.image_descriptors.size() > 0)
            LOGW("Image descriptors are bound to a null image, they are not backed by the guest yet");

        return descriptorInfo;
    }

    static Pipeline::CompiledPipeline MakeCompiledPipeline(InterconnectContext &ctx,
                                                                               const PackedPipelineState &packedState,
                                                                               const Pipeline::ShaderStage &shaderStage,
                                                                               span<vk::DescriptorSetLayoutBinding> layoutBindings) {
        if (gl::GlShaderTest::Get().IsEnabled()) {
            // The OpenGL ES backend dispatches the compute shaders, the Vulkan pipeline isn't made (the Vulkan driver of the test device doesn't run them either, see the quirk)
            return Pipeline::CompiledPipeline{
                .descriptorSetLayout = vk::raii::DescriptorSetLayout{nullptr},
                .pipelineLayout = vk::raii::PipelineLayout{nullptr},
                .pipeline = vk::raii::Pipeline{nullptr},
            };
        }

        vk::raii::DescriptorSetLayout descriptorSetLayout{ctx.gpu.vkDevice, vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlags{ctx.gpu.traits.supportsPushDescriptors ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR : vk::DescriptorSetLayoutCreateFlags{}},
            .pBindings = layoutBindings.data(),
            .bindingCount = static_cast<u32>(layoutBindings.size()),
        }};

        vk::raii::PipelineLayout pipelineLayout{ctx.gpu.vkDevice, vk::PipelineLayoutCreateInfo{
            .pSetLayouts = &*descriptorSetLayout,
            .setLayoutCount = 1,
        }};

        vk::PipelineShaderStageCreateInfo shaderStageInfo{
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = &*shaderStage.module,
            .pName = "main"
        };

        vk::ComputePipelineCreateInfo pipelineInfo{
            .stage = shaderStageInfo,
            .layout = *pipelineLayout,
        };


        if (ctx.gpu.traits.quirks.brokenMultithreadedPipelineCompilation)
            ctx.gpu.graphicsPipelineAssembler->WaitIdle();

        vk::raii::Pipeline pipeline{ctx.gpu.vkDevice, nullptr, pipelineInfo};

        return Pipeline::CompiledPipeline{
            .pipeline = std::move(pipeline),
            .pipelineLayout = std::move(pipelineLayout),
            .descriptorSetLayout = std::move(descriptorSetLayout),
        };
    }

    Pipeline::Pipeline(InterconnectContext &ctx, Textures &textures, ConstantBufferSet &constantBuffers, const PackedPipelineState &packedState, const ShaderBinary &shaderBinary)
        : shaderStage{MakePipelineShader(ctx, textures, constantBuffers, packedState, shaderBinary)},
          descriptorInfo{MakePipelineDescriptorInfo(shaderStage)},
          compiledPipeline{MakeCompiledPipeline(ctx, packedState, shaderStage, descriptorInfo.descriptorSetLayoutBindings)},
          sourcePackedState{packedState} {
        glPipelineId = GlComputePipelineId(packedState);
        storageBufferViews.resize(shaderStage.info.storage_buffers_descriptors.size());
    }

    void Pipeline::SyncCachedStorageBufferViews(ContextTag executionTag) {
        if (lastExecutionTag != executionTag) {
            for (auto &view : storageBufferViews)
                view.PurgeCaches();

            lastExecutionTag = executionTag;
        }
    }

    void Pipeline::PublishGlResources(InterconnectContext &ctx, ConstantBufferSet &constantBuffers, Samplers &samplers, Textures &textures) {
        u32 textureCount{};
        for (const auto &desc : shaderStage.info.texture_descriptors)
            textureCount += desc.count;
        gl::BeginPublishTextures(textureCount);

        vk::PipelineStageFlags srcStageMask{}, dstStageMask{};
        u32 textureIndex{};
        for (const auto &desc : shaderStage.info.texture_descriptors) {
            for (u32 arrayIdx{}; arrayIdx < desc.count; arrayIdx++) {
                BindlessHandle handle{ReadBindlessHandle(ctx, constantBuffers, desc, arrayIdx)};
                GetTextureBinding(ctx, desc, samplers, textures, handle, vk::PipelineStageFlagBits::eComputeShader, srcStageMask, dstStageMask, textureIndex++);
            }
        }

        u32 imageCount{};
        for (const auto &desc : shaderStage.info.image_descriptors)
            imageCount += desc.count;
        gl::BeginPublishImages(imageCount);

        u32 imageIndex{};
        for (const auto &desc : shaderStage.info.image_descriptors) {
            for (u32 arrayIdx{}; arrayIdx < desc.count; arrayIdx++) {
                BindlessHandle handle{ReadBindlessHandle(ctx, constantBuffers, desc, arrayIdx)};
                gl::PublishImageBinding(imageIndex++, textures.GetTexture(ctx, handle.textureIndex, desc.type), desc.is_written);
            }
        }
    }

    DescriptorUpdateInfo *Pipeline::SyncDescriptors(InterconnectContext &ctx, ConstantBufferSet &constantBuffers, Samplers &samplers, Textures &textures, vk::PipelineStageFlags &srcStageMask, vk::PipelineStageFlags &dstStageMask) {
        SyncCachedStorageBufferViews(ctx.executor.executionTag);

        u32 writeIdx{};
        auto writes{ctx.executor.allocator->AllocateUntracked<vk::WriteDescriptorSet>(descriptorInfo.totalWriteDescCount)};

        u32 bufferIdx{};
        auto bufferDescs{ctx.executor.allocator->AllocateUntracked<vk::DescriptorBufferInfo>(descriptorInfo.totalBufferDescCount)};
        auto bufferDescDynamicBindings{ctx.executor.allocator->AllocateUntracked<DynamicBufferBinding>(descriptorInfo.totalBufferDescCount)};
        u32 imageIdx{};
        auto imageDescs{ctx.executor.allocator->AllocateUntracked<vk::DescriptorImageInfo>(descriptorInfo.totalImageDescCount)};
        u32 texelBufferIdx{};
        auto texelBufferViews{ctx.executor.allocator->AllocateUntracked<vk::BufferView>(descriptorInfo.totalTexelBufferDescCount)};

        u32 storageBufferIdx{};
        u32 bindingIdx{};

        /**
         * @brief Adds descriptor writes for a single Vulkan descriptor type that uses buffer descriptors
         * @param count Total number of descriptors to write, including array elements
         */
        auto writeBufferDescs{[&](vk::DescriptorType type, const auto &descs, auto getBufferCb) {
            if (!descs.empty()) {
                // The underlying buffer bindings will be resolved from the dynamic ones during recording
                for (const auto &desc : descs) {
                    writes[writeIdx++] = {
                        .dstBinding = bindingIdx++,
                        .descriptorCount = desc.count,
                        .descriptorType = type,
                        .pBufferInfo = &bufferDescs[bufferIdx],
                    };

                    for (u32 arrayIdx{}; arrayIdx < desc.count; arrayIdx++)
                        bufferDescDynamicBindings[bufferIdx++] = getBufferCb(desc, arrayIdx);
                }
            }
        }};

        auto writeImageDescs{[&](vk::DescriptorType type, const auto &descs, auto getTextureCb) {
            if (!descs.empty()) {
                for (const auto &desc : descs) {
                    writes[writeIdx++] = {
                        .dstBinding = bindingIdx++,
                        .descriptorCount = desc.count,
                        .descriptorType = type,
                        .pImageInfo = &imageDescs[imageIdx],
                    };

                    for (u32 arrayIdx{}; arrayIdx < desc.count; arrayIdx++)
                        imageDescs[imageIdx++] = getTextureCb(desc, arrayIdx);
                }
            }
        }};

        writeBufferDescs(vk::DescriptorType::eUniformBuffer, shaderStage.info.constant_buffer_descriptors,
                         [&](const Shader::ConstantBufferDescriptor &desc, size_t arrayIdx) {
                             size_t cbufIdx{desc.index + arrayIdx};
                             return GetConstantBufferBinding(ctx, shaderStage.info.constant_buffer_used_sizes,
                                                             constantBuffers[cbufIdx].view, cbufIdx,
                                                             vk::PipelineStageFlagBits::eComputeShader,
                                                             srcStageMask, dstStageMask);
                         });

        writeBufferDescs(vk::DescriptorType::eStorageBuffer, shaderStage.info.storage_buffers_descriptors,
                         [&](const Shader::StorageBufferDescriptor &desc, size_t arrayIdx) {
                             auto binding{GetStorageBufferBinding(ctx, desc, constantBuffers[desc.cbuf_index],
                                                                  storageBufferViews[storageBufferIdx],
                                                                  vk::PipelineStageFlagBits::eComputeShader,
                                                                  srcStageMask, dstStageMask)};
                             storageBufferIdx += arrayIdx ? 0 : 1;
                             return binding;
                         });

        // Texel buffers and storage images aren't backed by the guest yet: every element is bound to a valid null descriptor so the shader reads zeros and writes nowhere instead of using an undefined descriptor. They still need to advance the binding index since the layout has them before the combined image samplers
        auto writeNullTexelBufferDescs{[&](vk::DescriptorType type, const auto &descs) {
            for (const auto &desc : descs) {
                writes[writeIdx++] = {
                    .dstBinding = bindingIdx++,
                    .descriptorCount = desc.count,
                    .descriptorType = type,
                    .pTexelBufferView = &texelBufferViews[texelBufferIdx],
                };

                for (u32 arrayIdx{}; arrayIdx < desc.count; arrayIdx++)
                    texelBufferViews[texelBufferIdx++] = textures.GetNullTexelBufferView(ctx);
            }
        }};
        writeNullTexelBufferDescs(vk::DescriptorType::eUniformTexelBuffer, shaderStage.info.texture_buffer_descriptors);
        writeNullTexelBufferDescs(vk::DescriptorType::eStorageTexelBuffer, shaderStage.info.image_buffer_descriptors);

        writeImageDescs(vk::DescriptorType::eCombinedImageSampler, shaderStage.info.texture_descriptors,
                        [&](const Shader::TextureDescriptor &desc, size_t arrayIdx) {
                            BindlessHandle handle{ReadBindlessHandle(ctx, constantBuffers, desc, arrayIdx)};
                            auto binding{GetTextureBinding(ctx, desc,
                                                           samplers, textures, handle,
                                                           vk::PipelineStageFlagBits::eComputeShader,
                                                           srcStageMask, dstStageMask)};
                            return binding.first;
                        });

        writeImageDescs(vk::DescriptorType::eStorageImage, shaderStage.info.image_descriptors,
                        [&](const Shader::ImageDescriptor &desc, size_t arrayIdx) {
                            return vk::DescriptorImageInfo{
                                .imageView = textures.GetNullTextureView(ctx)->GetView(),
                                .imageLayout = vk::ImageLayout::eGeneral,
                            };
                        });

        // Since we don't implement all descriptor types the number of writes might not match what's expected
        if (!writeIdx)
            return nullptr;

        return ctx.executor.allocator->EmplaceUntracked<DescriptorUpdateInfo>(DescriptorUpdateInfo{
            .writes = writes.first(writeIdx),
            .bufferDescs = bufferDescs.first(bufferIdx),
            .bufferDescDynamicBindings = bufferDescDynamicBindings.first(bufferIdx),
            .pipelineLayout = *compiledPipeline.pipelineLayout,
            .descriptorSetLayout = *compiledPipeline.descriptorSetLayout,
            .bindPoint = vk::PipelineBindPoint::eCompute,
            .descriptorSetIndex = 0,
        });
    }
}

