// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>
#include <string_view>
#include <GLES3/gl32.h>
#include <EGL/egl.h>
#include <cstdio>
#include <cstring>
#include <gpu/interconnect/common/tsc.h>
#include <fmt/format.h>
#include <gpu/interconnect/maxwell_3d/packed_pipeline_state.h>
#include "gl_render_target_cache.h"
#include "gl_texture_cache.h"
#include "gl_shader_test.h"
#include "gl_caps.h"
#include "gl_draw.h"

namespace skyline::gpu::gl {
    namespace engine = soc::gm20b::engine::maxwell3d::type;

    namespace {
        thread_local GlPipelineLayout publishedLayout;

        i64 NowMs() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        struct PresentTrace {
            std::atomic<const char *> stage{"none yet"};
            std::atomic<i64> stageMs{};
            std::atomic<u64> stageCount{}; //!< How many stages were entered (a frame has several)
            std::atomic<u32> drainIndex{}, drainTotal{};
            std::atomic<u64> drawNumber{};
            std::atomic<const char *> drawStep{"none yet"};
            std::atomic<i64> drawMs{};
            std::atomic<u64> drawPipeline{};
            std::atomic<u32> drawMode{}, drawCount{}, drawInstances{}, drawVertexBytes{}, drawIndexBytes{}, drawUniforms{};
            std::atomic<bool> drawIndexed{};
            std::atomic<const char *> commandKind{"none yet"};
            std::atomic<u64> shaderPipeline{};
            std::atomic<const char *> shaderStep{"none yet"};
            std::atomic<i64> shaderMs{};
        } trace;

        struct Widths {
            u8 components;
            u8 bytes; //!< The size of a component (0 for a packed format)
            bool packed;
            bool supported;
        };

        Widths GetWidths(u8 raw) {
            using W = engine::VertexAttribute::ComponentBitWidths;
            switch (static_cast<W>(raw)) {
                case W::R32_G32_B32_A32:
                    return {4, 4, false, true};
                case W::R32_G32_B32:
                    return {3, 4, false, true};
                case W::R16_G16_B16_A16:
                    return {4, 2, false, true};
                case W::R32_G32:
                    return {2, 4, false, true};
                case W::R16_G16_B16:
                    return {3, 2, false, true};
                case W::A8B8G8R8:
                case W::R8_G8_B8_A8:
                case W::X8B8G8R8:
                    return {4, 1, false, true}; // The components are named from the most significant to the least, in memory the red one is first
                case W::A2B10G10R10:
                    return {4, 0, true, true};
                case W::R16_G16:
                    return {2, 2, false, true};
                case W::R32:
                    return {1, 4, false, true};
                case W::R8_G8_B8:
                    return {3, 1, false, true};
                case W::G8R8:
                case W::R8_G8:
                    return {2, 1, false, true};
                case W::R16:
                    return {1, 2, false, true};
                case W::R8:
                case W::A8:
                    return {1, 1, false, true};
                default: // B10G11R11 and unknown values have no OpenGL ES vertex format
                    return {0, 0, false, false};
            }
        }
    }

    void PublishPipelineLayout(u64 pipelineId, const interconnect::maxwell3d::PackedPipelineState *packed) {
        auto &layout{publishedLayout};
        layout.pipelineId = 0;
        if (!pipelineId || !packed)
            return;

        layout.pipelineId = pipelineId;
        layout.cullMode = static_cast<u8>(packed->cullMode);
        layout.frontFaceClockwise = packed->frontFaceClockwise;
        layout.primitiveRestart = packed->primitiveRestartEnabled;
        layout.depthBias = packed->depthBiasEnable;
        layout.depthClamp = packed->depthClampEnable;
        layout.polygonMode = static_cast<u8>(packed->polygonMode); // vk::PolygonMode: 0 fill, 1 line, 2 point
        layout.patchSize = packed->patchSize;
        for (size_t i{}; i < DrawVertexAttributeCount; i++) {
            const auto &attribute{packed->vertexAttributes[i]};
            layout.attributes[i] = {
                .active = attribute.source == engine::VertexAttribute::Source::Active,
                .stream = static_cast<u8>(attribute.stream),
                .offset = static_cast<u16>(attribute.offset),
                .componentBitWidths = static_cast<u8>(attribute.componentBitWidths),
                .numericalType = static_cast<u8>(attribute.numericalType),
                .swapRAndB = attribute.swapRAndB,
            };
        }

        for (size_t i{}; i < DrawVertexStreamCount; i++) {
            const auto &binding{packed->vertexBindings[i]};
            layout.streams[i] = {.enabled = binding.enable, .instanced = binding.inputRate == 1, .divisor = binding.divisor};
        }
    }

    void TraceStage(const char *stage) {
        trace.stage.store(stage, std::memory_order_relaxed);
        trace.stageMs.store(NowMs(), std::memory_order_relaxed);
        trace.stageCount.fetch_add(1, std::memory_order_relaxed);
    }

    void TraceDrain(u32 index, u32 total) {
        trace.drainIndex.store(index, std::memory_order_relaxed);
        trace.drainTotal.store(total, std::memory_order_relaxed);
    }

    void TraceCommand(const char *kind) {
        trace.commandKind.store(kind, std::memory_order_relaxed);
    }

    void TraceShader(u64 pipelineId, const char *step) {
        trace.shaderPipeline.store(pipelineId, std::memory_order_relaxed);
        trace.shaderStep.store(step, std::memory_order_relaxed);
        trace.shaderMs.store(NowMs(), std::memory_order_relaxed);
    }

    void TraceDraw(const GlDrawCommand &command, const char *step) {
        if (trace.drawStep.load(std::memory_order_relaxed) == nullptr || std::string_view{step} == "start") {
            trace.drawNumber.fetch_add(1, std::memory_order_relaxed);
            trace.drawPipeline.store(command.pipelineId, std::memory_order_relaxed);
            trace.drawMode.store(command.mode, std::memory_order_relaxed);
            trace.drawCount.store(command.count, std::memory_order_relaxed);
            trace.drawInstances.store(command.instanceCount, std::memory_order_relaxed);
            trace.drawVertexBytes.store(static_cast<u32>(command.vertexData.size()), std::memory_order_relaxed);
            trace.drawIndexBytes.store(static_cast<u32>(command.indexData.size()), std::memory_order_relaxed);
            trace.drawUniforms.store(static_cast<u32>(command.uniforms.size()), std::memory_order_relaxed);
            trace.drawIndexed.store(command.indexed, std::memory_order_relaxed);
        }
        trace.drawStep.store(step, std::memory_order_relaxed);
        trace.drawMs.store(NowMs(), std::memory_order_relaxed);
    }

    void LogGlPresentTrace() {
        auto now{NowMs()};
        LOGE("OpenGL ES presentation thread: in the step '{}' for {} ms (step #{} since the start); running command {} of {} of the queue (a '{}' command)", trace.stage.load(), now - trace.stageMs.load(), trace.stageCount.load(), trace.drainIndex.load(), trace.drainTotal.load(), trace.commandKind.load());
        LOGE("OpenGL ES last draw (#{}): step '{}' since {} ms, pipeline {}, mode 0x{:X}, {} {}, {} instance(s), {} byte(s) of vertices, {} byte(s) of indices, {} uniform block(s)", trace.drawNumber.load(), trace.drawStep.load(), now - trace.drawMs.load(), trace.drawPipeline.load(), trace.drawMode.load(),
             trace.drawIndexed.load() ? "indexed count" : "count", trace.drawCount.load(), trace.drawInstances.load(), trace.drawVertexBytes.load(), trace.drawIndexBytes.load(), trace.drawUniforms.load());
        LOGE("OpenGL ES last shader work: pipeline {}, step '{}' since {} ms", trace.shaderPipeline.load(), trace.shaderStep.load(), now - trace.shaderMs.load());
        GlDrawStats::Get().Report();
    }

    namespace {
        thread_local u64 publishedComputePipeline;

        struct ComputeUse {
            u64 dispatches{};
            u32 gridX{}, gridY{}, gridZ{};
        };
        std::mutex computeMutex;
        std::map<u64, ComputeUse> computeUses; //!< By pipeline, what the dispatches of the last report were
    }

    namespace {
        std::mutex guestWriteMutex;
        std::vector<std::pair<const u8 *, size_t>> guestWrites;
    }

    void NoteGuestWrite(const u8 *address, size_t size) {
        if (!address || !size)
            return;

        std::scoped_lock lock{guestWriteMutex};
        if (!guestWrites.empty()) {
            // The copies of a frame are often one after the other: they are joined
            auto &last{guestWrites.back()};
            if (address >= last.first && address <= last.first + last.second) {
                last.second = std::max<size_t>(last.second, static_cast<size_t>(address - last.first) + size);
                return;
            }
        }
        if (guestWrites.size() < 8192)
            guestWrites.emplace_back(address, size);
    }

    std::vector<std::pair<const u8 *, size_t>> TakeGuestWrites() {
        std::scoped_lock lock{guestWriteMutex};
        return std::exchange(guestWrites, {});
    }

    void PublishComputePipeline(u64 pipelineId) {
        publishedComputePipeline = pipelineId;
    }

    u64 GetPublishedComputePipeline() {
        auto id{publishedComputePipeline};
        publishedComputePipeline = 0;
        return id;
    }

    void NoteComputeDispatch(u64 pipelineId, u32 gridX, u32 gridY, u32 gridZ) {
        std::scoped_lock lock{computeMutex};
        auto &use{computeUses[pipelineId]};
        use.dispatches++;
        use.gridX = gridX;
        use.gridY = gridY;
        use.gridZ = gridZ;
    }

    const GlPipelineLayout &GetPublishedPipelineLayout() {
        return publishedLayout;
    }

    GlDrawStats &GlDrawStats::Get() {
        static GlDrawStats stats;
        return stats;
    }

    void GlDrawStats::Report() {
        auto nowMs{std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
        auto last{lastReportMs.load(std::memory_order_relaxed)};
        if (nowMs - last < 5000 || !lastReportMs.compare_exchange_strong(last, nowMs))
            return;

        if (!queued)
            return;

        if (computeExecuted || computeSkippedNoProgram || computeSkippedUnsupported || computeSkippedTooLarge || computeErrors)
            LOGINF("OpenGL ES compute so far: {} dispatch(es) executed, {} with an OpenGL ES error; skipped: program not linked {}, resources that aren't handled yet {}, too much data {}; {} byte(s) of storage buffers uploaded and {} read back",
                   computeExecuted.load(), computeErrors.load(), computeSkippedNoProgram.load(), computeSkippedUnsupported.load(), computeSkippedTooLarge.load(), computeBytesRead.load(), computeBytesWritten.load());
        {
            std::scoped_lock lock{computeMutex};
            if (!computeUses.empty()) {
                std::string text;
                for (const auto &[id, use] : computeUses)
                    text += fmt::format(" shader {:016X} ({} dispatch(es), grid {}x{}x{})", id & ~0x8000000000000000ULL, use.dispatches, use.gridX, use.gridY, use.gridZ);
                LOGINF("OpenGL ES compute dispatches since the last report:{}", text);
                computeUses.clear();
            }
        }

        {
            // The memory of the whole process (the system kills it when it takes too much)
            u64 residentPages{};
            if (std::FILE *statm{std::fopen("/proc/self/statm", "r")}) {
                unsigned long long size{}, resident{};
                if (std::fscanf(statm, "%llu %llu", &size, &resident) == 2)
                    residentPages = resident;
                std::fclose(statm);
            }
            LOGINF("OpenGL ES process memory: {} MB resident", residentPages * 4096 / (1024 * 1024));
        }

        LOGINF("OpenGL ES draws so far: {} recorded, {} executed, {} with an OpenGL ES error; skipped: no pipeline {}, program not linked {}, no color target {}, topology {}, transform feedback {}, vertex format {}, unmapped memory {}, too much data {}, uniform blocks past the bindings {}; {} draw(s) flipped vertically; texture bindings {} ({} from render targets, {} through another format, {} unavailable, {} of the memory of a render target that matched none); draws with: culling {}, scissor {}, blending {}, depth test {}, stencil test {}, several targets {}, only depth {}, depth bias {}, primitive restart {}, patches {}, quads converted {}, polygon mode lines or points {}",
               queued.load(), executed.load(), glErrors.load(), noPipeline.load(), noProgram.load(), noColorTarget.load(), unsupportedTopology.load(), transformFeedback.load(), unsupportedAttribute.load(), unmappedMemory.load(), tooLarge.load(), uniformBuffersPast.load(), flippedDraws.load(), textureBindings.load(), renderTargetTextures.load(), relaxedRenderTargetTextures.load(), textureUnavailable.load(), textureMemoryMismatches.load(), culledDraws.load(), scissoredDraws.load(), blendedDraws.load(), depthTestedDraws.load(), stencilTestedDraws.load(), multiTargetDraws.load(), depthOnlyDraws.load(), depthBiasDraws.load(), restartDraws.load(), patchDraws.load(), convertedQuadDraws.load(), polygonModeDraws.load());
    }

    bool MakeVertexAttribute(const GlPipelineLayout::Attribute &source, GlVertexAttribute &attribute) {
        attribute = {};
        if (!source.active)
            return true; // Not an attribute (it stays disabled)

        auto widths{GetWidths(source.componentBitWidths)};
        if (!widths.supported)
            return false;

        using N = engine::VertexAttribute::NumericalType;
        auto numericalType{static_cast<N>(source.numericalType)};

        attribute.enabled = true;
        attribute.stream = source.stream;
        attribute.offset = source.offset;
        attribute.size = widths.components;

        if (widths.packed) {
            switch (numericalType) {
                case N::Unorm:
                    attribute.type = GL_UNSIGNED_INT_2_10_10_10_REV;
                    attribute.normalized = true;
                    return true;
                case N::Snorm:
                    attribute.type = GL_INT_2_10_10_10_REV;
                    attribute.normalized = true;
                    return true;
                case N::Uscaled:
                    attribute.type = GL_UNSIGNED_INT_2_10_10_10_REV;
                    return true;
                case N::Sscaled:
                    attribute.type = GL_INT_2_10_10_10_REV;
                    return true;
                default: // OpenGL ES has no integer vertex attributes of a packed type
                    return false;
            }
        }

        auto pick{[&](GLenum byteType, GLenum shortType, GLenum intType) -> GLenum {
            switch (widths.bytes) {
                case 1:
                    return byteType;
                case 2:
                    return shortType;
                case 4:
                    return intType;
                default:
                    return 0;
            }
        }};

        switch (numericalType) {
            case N::Float:
                attribute.type = pick(0, GL_HALF_FLOAT, GL_FLOAT);
                break;
            case N::Unorm:
                attribute.type = pick(GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, 0);
                attribute.normalized = true;
                break;
            case N::Snorm:
                attribute.type = pick(GL_BYTE, GL_SHORT, 0);
                attribute.normalized = true;
                break;
            case N::Uint:
                attribute.type = pick(GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT);
                attribute.integer = true;
                break;
            case N::Sint:
                attribute.type = pick(GL_BYTE, GL_SHORT, GL_INT);
                attribute.integer = true;
                break;
            case N::Uscaled:
                attribute.type = pick(GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT);
                break;
            case N::Sscaled:
                attribute.type = pick(GL_BYTE, GL_SHORT, GL_INT);
                break;
            default:
                return false;
        }
        return attribute.type != 0;
    }

    u32 VertexAttributeBytes(const GlPipelineLayout::Attribute &source) {
        auto widths{GetWidths(source.componentBitWidths)};
        if (!widths.supported)
            return 0;
        return widths.packed ? 4U : static_cast<u32>(widths.components) * widths.bytes;
    }

    u32 ToGlPrimitiveMode(u32 topology) {
        switch (static_cast<engine::DrawTopology>(topology)) {
            case engine::DrawTopology::Points:
                return GL_POINTS;
            case engine::DrawTopology::Lines:
                return GL_LINES;
            case engine::DrawTopology::LineLoop:
                return GL_LINE_LOOP;
            case engine::DrawTopology::LineStrip:
                return GL_LINE_STRIP;
            case engine::DrawTopology::Triangles:
                return GL_TRIANGLES;
            case engine::DrawTopology::TriangleStrip:
                return GL_TRIANGLE_STRIP;
            case engine::DrawTopology::TriangleFan:
                return GL_TRIANGLE_FAN;
            case engine::DrawTopology::LineListAdjcy:
                return GL_LINES_ADJACENCY;
            case engine::DrawTopology::LineStripAdjcy:
                return GL_LINE_STRIP_ADJACENCY;
            case engine::DrawTopology::TriangleListAdjcy:
                return GL_TRIANGLES_ADJACENCY;
            case engine::DrawTopology::TriangleStripAdjcy:
                return GL_TRIANGLE_STRIP_ADJACENCY;
            case engine::DrawTopology::Patch:
                return GL_PATCHES;
            default: // Quads, quad strips and polygons are converted to triangles by the backend before this
                return 0xFFFFFFFFU;
        }
    }

    namespace {
        // GL_EXT_clip_control: the same clip space as Vulkan (depth from 0 to 1 and, with the upper left origin, the image flipped vertically). The functions aren't exported by libGLESv2
        constexpr u32 ClipLowerLeft{0x8CA1}, ClipUpperLeft{0x8CA2}, ClipNegativeOneToOne{0x935E}, ClipZeroToOne{0x935F};
        using ClipControlFunction = void (*)(GLenum, GLenum);

        ClipControlFunction GetClipControl() {
            static ClipControlFunction function{[] {
                auto pointer{reinterpret_cast<ClipControlFunction>(eglGetProcAddress("glClipControlEXT"))};
                if (!pointer)
                    LOGINF("OpenGL ES: glClipControlEXT isn't available, the draws that need a vertical flip (almost all of them) come out upside down");
                return pointer;
            }()};
            return function;
        }
    }

    namespace {
        constexpr u32 SwizzleIdentity{0}, SwizzleZero{1}, SwizzleOne{2}, SwizzleR{3}, SwizzleG{4}, SwizzleB{5}, SwizzleA{6}; //!< The values of vk::ComponentSwizzle

        u32 WrapMode(interconnect::TextureSamplerControl::AddressMode mode) {
            using M = interconnect::TextureSamplerControl::AddressMode;
            switch (mode) {
                case M::Repeat:
                    return GL_REPEAT;
                case M::MirroredRepeat:
                    return GL_MIRRORED_REPEAT;
                case M::ClampToBorder:
                case M::MirrorClampToBorder:
                    return GL_CLAMP_TO_BORDER;
                case M::MirrorClampToEdge:
                case M::MirrorClamp:
                    // GL_MIRROR_CLAMP_TO_EDGE_EXT if the driver has GL_EXT_texture_mirror_clamp_to_edge, otherwise clamp to the edge is the closest
                    return GlCapabilities::Get().mirrorClampToEdge ? 0x8743U : static_cast<u32>(GL_CLAMP_TO_EDGE);
                default: // Clamp: no equivalent in OpenGL ES, the edge is the closest
                    return GL_CLAMP_TO_EDGE;
            }
        }

        u32 CompareFunction(interconnect::TextureSamplerControl::CompareOp op) {
            using O = interconnect::TextureSamplerControl::CompareOp;
            switch (op) {
                case O::Never:
                    return GL_NEVER;
                case O::Less:
                    return GL_LESS;
                case O::Equal:
                    return GL_EQUAL;
                case O::LessOrEqual:
                    return GL_LEQUAL;
                case O::Greater:
                    return GL_GREATER;
                case O::NotEqual:
                    return GL_NOTEQUAL;
                case O::GreaterOrEqual:
                    return GL_GEQUAL;
                default:
                    return GL_ALWAYS;
            }
        }

        /**
         * @brief What a texture channel reads when the guest asks for 'source' (a vk::ComponentSwizzle) of a texture whose OpenGL ES swizzle already makes it look like the guest format
         * @param channel 0 to 3 (the channel that is being set, used for the identity)
         * @param format How the format of the texture expands its channels
         * @return A GL_TEXTURE_SWIZZLE value
         */
        u32 ResolveSwizzle(u32 source, u32 channel, Swizzle format) {
            if (source == SwizzleIdentity)
                source = SwizzleR + channel;
            if (source == SwizzleZero)
                return GL_ZERO;
            if (source == SwizzleOne)
                return GL_ONE;

            u32 sourceChannel{source - SwizzleR}; // 0 to 3
            constexpr u32 Channels[]{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
            if (format == Swizzle::Gray) {
                if (sourceChannel < 3)
                    return GL_RED;
                return GL_ONE;
            } else if (format == Swizzle::RedGreen) {
                if (sourceChannel == 0)
                    return GL_RED;
                if (sourceChannel == 1)
                    return GL_GREEN;
                if (sourceChannel == 2)
                    return GL_ZERO;
                return GL_ONE;
            }
            return Channels[sourceChannel];
        }
    }

    u32 GlDrawResources::GetSampler(const std::array<u32, 8> &raw, bool integerTexture) {
        auto key{raw};
        if (integerTexture)
            key[7] ^= 0x80000000U; // The same sampler of the guest needs another object for the integer textures: they can only be read without filtering
        if (auto it{samplers.find(key)}; it != samplers.end())
            return it->second;

        interconnect::TextureSamplerControl control;
        std::memcpy(&control, raw.data(), sizeof(control));

        u32 sampler{};
        glGenSamplers(1, &sampler);

        using Filter = interconnect::TextureSamplerControl::Filter;
        using MipFilter = interconnect::TextureSamplerControl::MipFilter;
        bool minLinear{control.minFilter == Filter::Linear};
        u32 minFilter;
        switch (control.mipFilter) {
            case MipFilter::Nearest:
                minFilter = minLinear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
                break;
            case MipFilter::Linear:
                minFilter = minLinear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
                break;
            default:
                minFilter = minLinear ? GL_LINEAR : GL_NEAREST;
                break;
        }
        u32 magFilter{control.magFilter == Filter::Linear ? static_cast<u32>(GL_LINEAR) : static_cast<u32>(GL_NEAREST)};
        if (integerTexture && !control.depthCompareEnable) {
            minFilter = GL_NEAREST_MIPMAP_NEAREST;
            magFilter = GL_NEAREST;
        }

        glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(minFilter));
        glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(magFilter));
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, static_cast<GLint>(WrapMode(control.addressModeU)));
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, static_cast<GLint>(WrapMode(control.addressModeV)));
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, static_cast<GLint>(WrapMode(control.addressModeP)));
        if (control.depthCompareEnable) {
            glSamplerParameteri(sampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glSamplerParameteri(sampler, GL_TEXTURE_COMPARE_FUNC, static_cast<GLint>(CompareFunction(control.depthCompareOp)));
        }
        if (GlCapabilities::Get().anisotropic)
            glSamplerParameterf(sampler, 0x84FE, control.MaxAnisotropy()); // GL_TEXTURE_MAX_ANISOTROPY_EXT
        glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, control.MinLodClamp());
        glSamplerParameterf(sampler, GL_TEXTURE_MAX_LOD, control.MaxLodClamp());
        const GLfloat border[4]{control.borderColorR, control.borderColorG, control.borderColorB, control.borderColorA};
        glSamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR, border);

        samplers.emplace(key, sampler);
        return sampler;
    }

    GlDrawResources::GlDrawResources() {
        glGenVertexArrays(1, &vertexArray);
        glGenBuffers(1, &vertexBuffer);
        glGenBuffers(1, &indexBuffer);
    }

    GlDrawResources::~GlDrawResources() {
        glDeleteVertexArrays(1, &vertexArray);
        glDeleteBuffers(1, &vertexBuffer);
        glDeleteBuffers(1, &indexBuffer);
        for (auto buffer : uniformBuffers)
            if (buffer)
                glDeleteBuffers(1, &buffer);
        for (auto &[key, sampler] : samplers)
            glDeleteSamplers(1, &sampler);
    }

    namespace {
        /**
         * @brief The color of the center texel of the first level of a texture (a temporary framebuffer reads it), for the frame capture of the log: it says if a texture that a draw samples has anything in it
         */
        std::string ProbeTexture(GlTexture &texture) {
            const auto &format{texture.Format()};
            if (format.compressed || format.depthStencil || format.isInteger || texture.Target() != GL_TEXTURE_2D)
                return "not read";

            static u32 framebuffer{};
            if (!framebuffer)
                glGenFramebuffers(1, &framebuffer);
            GLint previous{};
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous);
            while (glGetError() != GL_NO_ERROR) {}
            glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.Name(), 0);

            std::string result{"not readable"};
            if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                bool isFloat{format.type == GL_FLOAT || format.type == GL_HALF_FLOAT || format.type == GL_UNSIGNED_INT_10F_11F_11F_REV};
                GLint x{static_cast<GLint>(texture.Width() / 2)}, y{static_cast<GLint>(texture.Height() / 2)};
                if (isFloat) {
                    float rgba[4]{};
                    glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, rgba);
                    result = fmt::format("({:.2f}, {:.2f}, {:.2f}, {:.2f})", rgba[0], rgba[1], rgba[2], rgba[3]);
                } else {
                    u8 rgba[4]{};
                    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                    result = fmt::format("({:.2f}, {:.2f}, {:.2f}, {:.2f})", rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f, rgba[3] / 255.0f);
                }
                if (glGetError() != GL_NO_ERROR)
                    result = "not readable";
            }
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous));
            return result;
        }
    }

    void GlDrawResources::BindTextures(GlRenderContext &context, const std::vector<GlTextureBinding> &textures, GlDrawStats &stats, std::string *captureText) {
        for (const auto &binding : textures) {
            if (binding.unit >= DrawMaxTextureBindings)
                continue;

            stats.textureBindings++;
            GlTexture *texture{context.renderTargets.Find(binding.guest)}; // A render target that was drawn to is sampled from the texture that the draws wrote
            std::shared_ptr<GlTexture> uploaded;
            if (texture) {
                stats.renderTargetTextures++;
                context.renderTargets.NoteUse(texture, GlRenderTargetCache::Use::Sample);
            } else if ((texture = context.renderTargets.FindCompatible(binding.guest))) {
                // The same memory and size with another format (the guest samples an sRGB render target as a normalized texture, for example): the render target is still what has the image
                stats.renderTargetTextures++;
                stats.relaxedRenderTargetTextures++;
                context.renderTargets.NoteUse(texture, GlRenderTargetCache::Use::SampleRelaxed);
            } else {
                try {
                    uploaded = context.textures.FindOrCreate(binding.guest);
                    texture = uploaded.get();
                    if (context.renderTargets.FindByAddress(binding.guest.mappings.empty() ? nullptr : binding.guest.mappings.front().data())) {
                        stats.textureMemoryMismatches++; // The memory is the one of a render target but no render target matched: what is sampled is a copy of the guest memory, which the GPU didn't write
                        context.renderTargets.LogMismatch(binding.guest);
                    }
                } catch (const std::exception &e) {
                    stats.textureUnavailable++;
                    if (loggedTextureFailures < 12) {
                        loggedTextureFailures++;
                        LOGINF("OpenGL ES draw: texture {}x{} {} can't be sampled: {}", binding.guest.dimensions.width, binding.guest.dimensions.height, (binding.guest.format ? vk::to_string(binding.guest.format->vkFormat) : std::string{"unknown"}), e.what());
                    }
                }
            }

            if (captureText)
                *captureText += fmt::format(" [unit {}: {}x{} {} at {} ({} mapping(s), tiling {}, {} layer(s), view {}){} center {}]", binding.unit, binding.guest.dimensions.width, binding.guest.dimensions.height,
                                               binding.guest.format ? vk::to_string(binding.guest.format->vkFormat) : std::string{"?"}, fmt::ptr(binding.guest.mappings.empty() ? nullptr : binding.guest.mappings.front().data()),
                                               binding.guest.mappings.size(), static_cast<u32>(binding.guest.tileConfig.mode), binding.guest.layerCount, vk::to_string(binding.guest.viewType),
                                               texture ? (context.renderTargets.Find(binding.guest) ? " render target" : (context.renderTargets.FindCompatible(binding.guest) ? " render target through another format" : " from memory")) : " NONE",
                                               texture ? ProbeTexture(*texture) : std::string{"-"});
            glActiveTexture(GL_TEXTURE0 + binding.unit);
            if (!texture) {
                glBindTexture(GL_TEXTURE_2D, 0);
                glBindSampler(binding.unit, 0);
                continue;
            }

            glBindTexture(texture->Target(), texture->Name());
            u32 packedSwizzle{static_cast<u32>(binding.swizzle[0]) | static_cast<u32>(binding.swizzle[1]) << 8 | static_cast<u32>(binding.swizzle[2]) << 16 | static_cast<u32>(binding.swizzle[3]) << 24};
            if (appliedSwizzle.size() > 4096)
                appliedSwizzle.clear(); // Textures that were destroyed leave entries behind, the next bindings set their swizzle again
            auto applied{appliedSwizzle.find(texture->Id())};
            if (applied == appliedSwizzle.end() || applied->second != packedSwizzle) {
                const u32 parameters[4]{GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A};
                for (u32 channel{}; channel < 4; channel++)
                    glTexParameteri(texture->Target(), parameters[channel], static_cast<GLint>(ResolveSwizzle(binding.swizzle[channel], channel, texture->Format().swizzle)));
                appliedSwizzle[texture->Id()] = packedSwizzle;
            }
            glBindSampler(binding.unit, GetSampler(binding.sampler, texture->Format().isInteger || texture->Format().depthStencil != 0));
        }
        glActiveTexture(GL_TEXTURE0);
    }

    void GlDrawResources::BindUniformBuffers(const std::vector<GlUniformData> &uniforms, GlDrawStats &stats) {
        static const std::vector<u8> zeros(DrawUniformBlockSize);
        for (const auto &uniform : uniforms) {
            if (uniform.binding >= DrawMaxUniformBindings) {
                stats.uniformBuffersPast++;
                continue;
            }

            auto &buffer{uniformBuffers[uniform.binding]};
            bool created{!buffer};
            if (created) {
                glGenBuffers(1, &buffer);
                glBindBuffer(GL_UNIFORM_BUFFER, buffer);
                glBufferData(GL_UNIFORM_BUFFER, DrawUniformBlockSize, zeros.data(), GL_DYNAMIC_DRAW);
            } else {
                glBindBuffer(GL_UNIFORM_BUFFER, buffer);
            }

            auto &held{uploaded[uniform.binding]};
            if (held != uniform.data) {
                if (uniform.data && !uniform.data->empty())
                    glBufferSubData(GL_UNIFORM_BUFFER, 0, static_cast<GLsizeiptr>(std::min<size_t>(uniform.data->size(), DrawUniformBlockSize)), uniform.data->data());
                else if (!created)
                    glBufferSubData(GL_UNIFORM_BUFFER, 0, DrawUniformBlockSize, zeros.data()); // A constant buffer that isn't bound reads zeros
                held = uniform.data;
            }
            glBindBufferBase(GL_UNIFORM_BUFFER, uniform.binding, buffer);
        }

    }

    void GlComputeResults::Store(u64 address, const u8 *data, size_t size) {
        constexpr size_t MaxBytes{96 * 1024 * 1024};
        constexpr size_t MaxEntries{512};

        for (auto &entry : entries) {
            if (entry.address == address && entry.data.size() == size) {
                std::memcpy(entry.data.data(), data, size); // The same buffer, written again
                return;
            }
        }

        // The oldest ones go when there is too much
        while (!entries.empty() && (entries.size() >= MaxEntries || totalBytes + size > MaxBytes)) {
            totalBytes -= entries.front().data.size();
            entries.erase(entries.begin());
        }
        entries.push_back({address, std::vector<u8>(data, data + size)});
        totalBytes += size;
    }

    bool GlComputeResults::Intersects(u64 address, size_t size) const {
        for (const auto &entry : entries)
            if (entry.address < address + size && address < entry.address + entry.data.size())
                return true;
        return false;
    }

    void GlComputeResults::Overlay(u64 address, u8 *destination, size_t size) const {
        for (const auto &entry : entries) {
            u64 start{std::max<u64>(entry.address, address)};
            u64 end{std::min<u64>(entry.address + entry.data.size(), address + size)};
            if (start < end)
                std::memcpy(destination + (start - address), entry.data.data() + (start - entry.address), end - start);
        }
    }

    void GlDrawResources::BeginFrameCapture() {
        i64 now{NowMs()};
        if (captures >= 3 || now < nextCaptureMs || !GlDrawStats::Get().executed)
            return;

        if (!nextCaptureMs) {
            nextCaptureMs = now + 25000; // Once the game has run for a while
            return;
        }

        capturing = true;
        captures++;
        captureDraws = 0;
        captureTotal = 0;
        captureDepthOnly = 0;
        nextCaptureMs = now + 20000;
        LOGINF("OpenGL ES frame capture #{} starts: every draw of this frame is listed (up to 250) with the color of the pixel at the center of its viewport after it", captures);
    }

    void GlDrawResources::EndFrameCapture() {
        if (!capturing)
            return;
        capturing = false;
        LOGINF("OpenGL ES frame capture ends: {} draw(s) were run in the frame, {} are listed, {} of them without a color target", captureTotal, captureDraws, captureDepthOnly);
    }

    void GlDrawResources::ExecuteCompute(GlRenderContext &context, const GlComputeCommand &command) {
        auto &stats{GlDrawStats::Get()};
        stats.Report();
        TraceCommand("compute");

        GLuint program{GlShaderTest::Get().GetProgram(command.pipelineId)};
        if (!program) {
            stats.computeSkippedNoProgram++;
            return;
        }

        while (glGetError() != GL_NO_ERROR) {}

        glUseProgram(program);
        BindUniformBuffers(command.uniforms, stats);

        // The textures that the shader samples (the same way as the draws do)
        BindTextures(context, command.textures, stats, nullptr);

        // The storage images: the texture of the guest is made as a render target (so the draws that sample it find what the shader wrote) and bound to its image unit. The image formats of OpenGL ES are only some of
        // the formats of the textures: the others can't be bound and the shader writes nowhere
        constexpr u32 ImageFormats[]{GL_RGBA32F, GL_RGBA16F, GL_R32F, GL_RGBA8, GL_RGBA8_SNORM, GL_RGBA32UI, GL_RGBA16UI, GL_RGBA8UI, GL_R32UI, GL_RGBA32I, GL_RGBA16I, GL_RGBA8I, GL_R32I};
        for (const auto &image : command.images) {
            GlTexture *texture{};
            try {
                texture = context.renderTargets.FindOrCreate(image.guest);
            } catch (const std::exception &e) {
                static u32 failures{};
                if (failures++ < 8)
                    LOGINF("OpenGL ES compute: a storage image can't be made: {}", e.what());
            }

            if (!texture || std::ranges::find(ImageFormats, texture->Format().internalFormat) == std::end(ImageFormats) || texture->Target() != GL_TEXTURE_2D) {
                static u32 skipped{};
                if (skipped++ < 8)
                    LOGINF("OpenGL ES compute: the storage image {}x{} {} can't be bound (the format has no OpenGL ES image format), the shader writes nowhere", image.guest.dimensions.width, image.guest.dimensions.height,
                           image.guest.format ? vk::to_string(image.guest.format->vkFormat) : std::string{"?"});
                continue;
            }

            context.renderTargets.NoteUse(texture, GlRenderTargetCache::Use::Draw);
            glBindImageTexture(image.unit, texture->Name(), 0, GL_FALSE, 0, image.written ? GL_READ_WRITE : GL_READ_ONLY, texture->Format().internalFormat);
        }

        // The storage buffers: the memory as it was when the dispatch was recorded, with what the earlier dispatches wrote applied over it
        std::vector<u8> patched;
        for (const auto &storage : command.storage) {
            if (storage.binding >= storageBuffers.size())
                continue;

            auto &buffer{storageBuffers[storage.binding]};
            if (!buffer)
                glGenBuffers(1, &buffer);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);

            const u8 *data{storage.data.data()};
            if (computeResults.Intersects(storage.address, storage.data.size())) {
                patched = storage.data;
                computeResults.Overlay(storage.address, patched.data(), patched.size());
                data = patched.data();
            }
            glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(std::max<size_t>(storage.data.size(), 16)), data, GL_DYNAMIC_COPY);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, storage.binding, buffer);
            stats.computeBytesRead += storage.data.size();
        }

        TraceCommand("compute (dispatching)");
        glDispatchCompute(command.gridX, command.gridY, command.gridZ);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);

        // What the shader wrote goes to the results, where the draws and the dispatches that come after find it
        for (const auto &storage : command.storage) {
            if (!storage.written || storage.binding >= storageBuffers.size() || storage.data.empty())
                continue;

            glBindBuffer(GL_SHADER_STORAGE_BUFFER, storageBuffers[storage.binding]);
            if (const void *mapped{glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(storage.data.size()), GL_MAP_READ_BIT)}) {
                computeResults.Store(storage.address, static_cast<const u8 *>(mapped), storage.data.size());
                glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
                stats.computeBytesWritten += storage.data.size();
            }
        }

        if (auto error{glGetError()}; error != GL_NO_ERROR) {
            stats.computeErrors++;
            static u32 logged{};
            if (logged++ < 8)
                LOGINF("OpenGL ES compute dispatch failed with error 0x{:X}: shader {:016X}, grid {}x{}x{}, {} storage buffer(s)", error, command.pipelineId & ~0x8000000000000000ULL, command.gridX, command.gridY, command.gridZ, command.storage.size());
            while (glGetError() != GL_NO_ERROR) {}
        } else {
            stats.computeExecuted++;
        }

        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        TraceCommand("compute (done)");
    }

    void GlDrawResources::Execute(GlRenderContext &context, const GlDrawCommand &command) {
        auto &stats{GlDrawStats::Get()};
        stats.Report();
        TraceCommand("draw");
        TraceDraw(command, "start");

        GLuint program{GlShaderTest::Get().GetProgram(command.pipelineId)};
        if (!program) {
            stats.noProgram++; // The program is linked a few pipelines per frame, so the first draws of a pipeline are skipped
            return;
        }

        // The render targets: the color ones by slot and the depth one
        std::array<GlTexture *, 8> colorTargets{};
        GlTexture *firstTarget{};
        for (u32 i{}; i < command.colorTargetCount; i++) {
            if (command.hasColorTarget[i]) {
                colorTargets[i] = context.renderTargets.FindOrCreate(command.colorTargets[i]);
                if (!firstTarget)
                    firstTarget = colorTargets[i];
            }
        }
        GlTexture *depthTarget{command.hasDepthTarget ? context.renderTargets.FindOrCreate(command.depthTarget) : nullptr};
        if (!firstTarget && !depthTarget) {
            stats.noColorTarget++;
            return;
        }
        GLuint framebuffer{context.renderTargets.Framebuffer(colorTargets, depthTarget)}; // First: making it binds the draw framebuffer

        // Errors of earlier commands would be taken for errors of the draw
        while (glGetError() != GL_NO_ERROR) {}

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
        GLenum drawBuffers[8];
        for (u32 i{}; i < 8; i++)
            drawBuffers[i] = colorTargets[i] ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
        glDrawBuffers(static_cast<GLsizei>(std::max<u32>(command.colorTargetCount, 1)), drawBuffers);

        glViewport(command.viewportX, command.viewportY, command.viewportWidth, command.viewportHeight);
        if (command.scissorEnable) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(command.scissorX, command.scissorY, command.scissorWidth, command.scissorHeight);
        } else {
            glDisable(GL_SCISSOR_TEST);
        }

        // The faces: the culling and which faces are the front ones (the clip control that flips the image flips them too, like a viewport with a negative height does in Vulkan)
        if (command.cullEnable) {
            glEnable(GL_CULL_FACE);
            glCullFace(command.cullFace);
            glFrontFace(command.frontFace);
        } else {
            glDisable(GL_CULL_FACE);
        }

        if (depthTarget) {
            const auto &state{command.depthStencil};
            if (state.depthTest) {
                glEnable(GL_DEPTH_TEST);
                glDepthFunc(state.depthFunction);
            } else {
                glDisable(GL_DEPTH_TEST);
            }
            glDepthMask(state.depthWrite ? GL_TRUE : GL_FALSE);

            if (state.stencilTest && depthTarget->Format().depthStencil == 2) {
                glEnable(GL_STENCIL_TEST);
                glStencilFuncSeparate(GL_FRONT, state.front.function, static_cast<GLint>(state.front.reference), state.front.valueMask);
                glStencilOpSeparate(GL_FRONT, state.front.fail, state.front.depthFail, state.front.pass);
                glStencilMaskSeparate(GL_FRONT, state.front.writeMask);
                glStencilFuncSeparate(GL_BACK, state.back.function, static_cast<GLint>(state.back.reference), state.back.valueMask);
                glStencilOpSeparate(GL_BACK, state.back.fail, state.back.depthFail, state.back.pass);
                glStencilMaskSeparate(GL_BACK, state.back.writeMask);
            } else {
                glDisable(GL_STENCIL_TEST);
            }
        } else {
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
        }

        // Blending and the color write mask of every color render target
        for (u32 i{}; i < command.colorTargetCount; i++) {
            if (!colorTargets[i])
                continue;

            u8 mask{command.colorMasks[i]};
            glColorMaski(i, (mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0);
            const auto &blend{command.blends[i]};
            if (blend.enable) {
                glEnablei(GL_BLEND, i);
                glBlendEquationSeparatei(i, blend.colorOp, blend.alphaOp);
                glBlendFuncSeparatei(i, blend.colorSource, blend.colorDestination, blend.alphaSource, blend.alphaDestination);
            } else {
                glDisablei(GL_BLEND, i);
            }
        }

        // Tessellation: the patches have as many control points as the pipeline says
        if (command.mode == GL_PATCHES) {
            glPatchParameteri(GL_PATCH_VERTICES, static_cast<GLint>(std::max<u32>(command.patchSize, 1)));
            stats.patchDraws++;
        }

        // Depth clamp: only with GL_EXT_depth_clamp (see GlCapabilities)
        const bool hasDepthClamp{GlCapabilities::Get().depthClamp};
        constexpr GLenum DepthClampEnum{0x864F}; // GL_DEPTH_CLAMP_EXT
        if (hasDepthClamp) {
            if (command.depthClampEnable)
                glEnable(DepthClampEnum);
            else
                glDisable(DepthClampEnum);
        }

        // What the draws use (the log says how many of each)
        if (command.cullEnable)
            stats.culledDraws++;
        if (command.scissorEnable)
            stats.scissoredDraws++;
        if (command.depthBiasEnable)
            stats.depthBiasDraws++;
        if (command.primitiveRestart && command.indexed)
            stats.restartDraws++;
        if (command.colorTargetCount > 1)
            stats.multiTargetDraws++;
        if (!firstTarget)
            stats.depthOnlyDraws++;
        if (depthTarget && command.depthStencil.depthTest)
            stats.depthTestedDraws++;
        if (depthTarget && command.depthStencil.stencilTest)
            stats.stencilTestedDraws++;
        for (u32 i{}; i < command.colorTargetCount; i++)
            if (colorTargets[i] && command.blends[i].enable) {
                stats.blendedDraws++;
                break;
            }
        for (u32 i{}; i < command.colorTargetCount; i++)
            if (colorTargets[i])
                context.renderTargets.NoteUse(colorTargets[i], GlRenderTargetCache::Use::Draw);
        if (depthTarget)
            context.renderTargets.NoteUse(depthTarget, GlRenderTargetCache::Use::Draw);

        // The polygon mode with GL_NV_polygon_mode (without it the backend makes lines or points out of the triangles, see RecordDraw)
        using PolygonModeFunction = void (*)(GLenum, GLenum);
        static const PolygonModeFunction polygonModeNv{GlCapabilities::Get().polygonMode ? reinterpret_cast<PolygonModeFunction>(eglGetProcAddress("glPolygonModeNV")) : nullptr};
        if (polygonModeNv && command.nativePolygonMode)
            polygonModeNv(GL_FRONT_AND_BACK, command.nativePolygonMode == 1 ? 0x1B01U : 0x1B00U); // GL_LINE_NV, GL_POINT_NV

        // The depth offset of the polygons (the clamp of the offset needs an extension) and the constant color of the blending
        if (command.depthBiasEnable) {
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(command.depthBiasSlope, command.depthBiasUnits);
        } else {
            glDisable(GL_POLYGON_OFFSET_FILL);
        }
        glBlendColor(command.blendConstants[0], command.blendConstants[1], command.blendConstants[2], command.blendConstants[3]);

        // Primitive restart: OpenGL ES only has the one with the biggest index of the type of the indices, what the games use
        if (command.primitiveRestart && command.indexed)
            glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        else
            glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);

        auto clipControl{GetClipControl()};
        if (clipControl)
            clipControl(command.flipY ? ClipUpperLeft : ClipLowerLeft, ClipZeroToOne);
        glDepthRangef(command.minDepth, command.maxDepth);
        if (command.flipY)
            stats.flippedDraws++;
        if (loggedViewports < 3 && (command.viewportWidth != lastViewportWidth || command.flipY != lastFlip)) {
            loggedViewports++;
            lastViewportWidth = command.viewportWidth;
            lastFlip = command.flipY;
            LOGINF("OpenGL ES draw viewport: {}x{} at ({}, {}), flipped vertically: {}, depth {} to {}, glClipControlEXT {}", command.viewportWidth, command.viewportHeight, command.viewportX, command.viewportY, command.flipY, command.minDepth, command.maxDepth, clipControl ? "available" : "NOT available");
        }

        glUseProgram(program);
        glBindVertexArray(vertexArray);

        // The vertices
        TraceDraw(command, "uploading the vertices");
        glBindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
        // What the compute shaders wrote to the memory of a stream (the skinned vertices, for example) goes over the copy that was made when the draw was recorded
        const u8 *vertexBytes{command.vertexData.data()};
        std::vector<u8> patchedVertices;
        for (const auto &stream : command.streams) {
            if (!stream.enabled || !stream.guestBytes || !computeResults.Intersects(stream.guestAddress, stream.guestBytes))
                continue;
            if (patchedVertices.empty())
                patchedVertices = command.vertexData;
            computeResults.Overlay(stream.guestAddress, patchedVertices.data() + stream.dataOffset, stream.guestBytes);
            vertexBytes = patchedVertices.data();
        }
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(std::max<size_t>(command.vertexData.size(), 16)), command.vertexData.empty() ? nullptr : vertexBytes, GL_STREAM_DRAW);
        for (u32 i{}; i < DrawVertexStreamCount; i++) {
            const auto &stream{command.streams[i]};
            if (!stream.enabled)
                continue;
            glBindVertexBuffer(i, vertexBuffer, static_cast<GLintptr>(stream.dataOffset), static_cast<GLsizei>(stream.stride));
            glVertexBindingDivisor(i, stream.divisor);
        }

        for (u32 i{}; i < DrawVertexAttributeCount; i++) {
            const auto &attribute{command.attributes[i]};
            if (!attribute.enabled) {
                glDisableVertexAttribArray(i);
                continue;
            }

            glEnableVertexAttribArray(i);
            if (attribute.integer)
                glVertexAttribIFormat(i, attribute.size, attribute.type, attribute.offset);
            else
                glVertexAttribFormat(i, attribute.size, attribute.type, attribute.normalized ? GL_TRUE : GL_FALSE, attribute.offset);
            glVertexAttribBinding(i, attribute.stream);
        }

        // The constant buffers: every uniform block is bound to a buffer that is as big as the block (see DrawUniformBlockSize)
        TraceDraw(command, "uploading the constant buffers");
        BindUniformBuffers(command.uniforms, stats);

        // The textures and samplers: the unit of a sampler is the index it has in the pipeline
        TraceDraw(command, "binding the textures");
        std::string captureTextures;
        BindTextures(context, command.textures, stats, capturing ? &captureTextures : nullptr);

        if (command.indexed) {
            TraceDraw(command, "uploading the indices");
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexBuffer);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(command.indexData.size()), command.indexData.data(), GL_STREAM_DRAW);
            TraceDraw(command, "inside glDrawElementsInstancedBaseVertex");
            glDrawElementsInstancedBaseVertex(command.mode, static_cast<GLsizei>(command.count), command.indexType, nullptr, static_cast<GLsizei>(command.instanceCount), command.baseVertex);
        } else {
            TraceDraw(command, "inside glDrawArraysInstanced");
            glDrawArraysInstanced(command.mode, 0, static_cast<GLsizei>(command.count), static_cast<GLsizei>(command.instanceCount));
        }

        if (clipControl)
            clipControl(ClipLowerLeft, ClipNegativeOneToOne); // The rest of the backend (the gallery, the blits) draws with the default clip space

        TraceDraw(command, "checking for errors (glGetError waits for the driver)");
        if (auto error{glGetError()}; error != GL_NO_ERROR) {
            stats.glErrors++;
            if (loggedErrors < 12) {
                loggedErrors++;
                LOGINF("OpenGL ES draw failed with error 0x{:X}: pipeline {}, mode 0x{:X}, {} {}, {} instance(s), base vertex {}, {} byte(s) of vertices, target {}x{}", error, command.pipelineId, command.mode,
                       command.indexed ? "indexed count" : "count", command.count, command.instanceCount, command.baseVertex, command.vertexData.size(), firstTarget ? firstTarget->Width() : 0, firstTarget ? firstTarget->Height() : 0);
            }
            while (glGetError() != GL_NO_ERROR) {}
        } else {
            stats.executed++;
        }

        if (capturing)
            captureTotal++;
        if (capturing && !firstTarget && captureDepthOnly++ >= 12) {
            // The depth only draws (the shadows and the depth pass are hundreds) are counted, the ones that make the image are the ones to see
        } else if (capturing && captureDraws++ < 250) {
            // The pixel at the center of the viewport after the draw
            std::string pixel{"not read"};
            if (firstTarget && firstTarget->Format().depthStencil == 0 && !firstTarget->Format().isInteger) {
                u32 type{firstTarget->Format().type};
                bool isFloat{type == GL_FLOAT || type == GL_HALF_FLOAT || type == GL_UNSIGNED_INT_10F_11F_11F_REV};
                GLint x{command.viewportX + command.viewportWidth / 2}, y{command.viewportY + command.viewportHeight / 2};
                glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
                glReadBuffer(GL_COLOR_ATTACHMENT0 + [&] { for (u32 i{}; i < 8; i++) if (colorTargets[i]) return i; return 0U; }());
                if (isFloat) {
                    float rgba[4]{};
                    glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, rgba);
                    pixel = fmt::format("({:.3f}, {:.3f}, {:.3f}, {:.3f})", rgba[0], rgba[1], rgba[2], rgba[3]);
                } else {
                    u8 rgba[4]{};
                    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                    pixel = fmt::format("({:.3f}, {:.3f}, {:.3f}, {:.3f})", rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f, rgba[3] / 255.0f);
                }
                while (glGetError() != GL_NO_ERROR) {}
            }

            std::string targetText;
            for (u32 i{}; i < command.colorTargetCount; i++)
                if (colorTargets[i] && command.colorTargets[i].format)
                    targetText += fmt::format(" [target {}: {}x{} {} at {}]", i, command.colorTargets[i].dimensions.width, command.colorTargets[i].dimensions.height, vk::to_string(command.colorTargets[i].format->vkFormat),
                                              fmt::ptr(command.colorTargets[i].mappings.empty() ? nullptr : command.colorTargets[i].mappings.front().data()));
            const auto &blend{command.blends[0]};
            LOGINF("capture draw {}: pipeline {}, mode 0x{:X}, {} {} x {} instance(s), {} target(s) first {}x{}, depth target {}, viewport {}x{} at ({}, {}), blend {} (0x{:X} 0x{:X}), depth test {} (0x{:X}, write {}), cull {} (face 0x{:X}, front 0x{:X}), scissor {} ({}x{} at {}, {}), {} uniform(s), textures:{}, targets:{}, after the draw the center pixel is {}",
                   captureDraws, command.pipelineId, command.mode, command.indexed ? "indexed" : "arrays", command.count, command.instanceCount, command.colorTargetCount, firstTarget ? firstTarget->Width() : 0, firstTarget ? firstTarget->Height() : 0,
                   depthTarget ? "yes" : "no", command.viewportWidth, command.viewportHeight, command.viewportX, command.viewportY, blend.enable ? "on" : "off", blend.colorSource, blend.colorDestination,
                   command.depthStencil.depthTest ? "on" : "off", command.depthStencil.depthFunction, command.depthStencil.depthWrite, command.cullEnable ? "on" : "off", command.cullFace, command.frontFace,
                   command.scissorEnable ? "on" : "off", command.scissorWidth, command.scissorHeight, command.scissorX, command.scissorY, command.uniforms.size(), captureTextures, targetText, pixel);
        }

        // The rest of the backend (the gallery, the blits, the clears) draws with the default state
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        glDisable(GL_POLYGON_OFFSET_FILL);
        if (polygonModeNv && command.nativePolygonMode)
            polygonModeNv(GL_FRONT_AND_BACK, 0x1B02U); // GL_FILL_NV
        if (hasDepthClamp)
            glDisable(DepthClampEnum);
        for (u32 i{}; i < command.colorTargetCount; i++)
            glDisablei(GL_BLEND, i);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        TraceDraw(command, "done");
    }
}
