// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <chrono>
#include <string_view>
#include <GLES3/gl32.h>
#include <EGL/egl.h>
#include <fmt/format.h>
#include <gpu/interconnect/maxwell_3d/packed_pipeline_state.h>
#include "gl_render_target_cache.h"
#include "gl_shader_test.h"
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

        LOGINF("OpenGL ES draws so far: {} recorded, {} executed, {} with an OpenGL ES error; skipped: no pipeline {}, program not linked {}, no color target {}, topology {}, transform feedback {}, vertex format {}, unmapped memory {}, too much data {}, uniform blocks past the bindings {}; {} draw(s) flipped vertically",
               queued.load(), executed.load(), glErrors.load(), noPipeline.load(), noProgram.load(), noColorTarget.load(), unsupportedTopology.load(), transformFeedback.load(), unsupportedAttribute.load(), unmappedMemory.load(), tooLarge.load(), uniformBuffersPast.load(), flippedDraws.load());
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
            default: // Quads, quad strips and polygons need a conversion (phase 5), patches need tessellation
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

        GlTexture *target{context.renderTargets.FindOrCreate(command.colorTarget)};
        if (!target) {
            stats.noColorTarget++;
            return;
        }
        GLuint framebuffer{context.renderTargets.Framebuffer(*target)}; // First: making it binds the draw framebuffer

        // Errors of earlier commands would be taken for errors of the draw
        while (glGetError() != GL_NO_ERROR) {}

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
        constexpr GLenum DrawBuffer{GL_COLOR_ATTACHMENT0};
        glDrawBuffers(1, &DrawBuffer);

        // The fixed function state isn't translated yet (phase 5): the state of the draws that ran before is reset here
        glViewport(command.viewportX, command.viewportY, command.viewportWidth, command.viewportHeight);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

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
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(std::max<size_t>(command.vertexData.size(), 16)), command.vertexData.empty() ? nullptr : command.vertexData.data(), GL_STREAM_DRAW);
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
        static const std::vector<u8> zeros(DrawUniformBlockSize);
        for (const auto &uniform : command.uniforms) {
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
                       command.indexed ? "indexed count" : "count", command.count, command.instanceCount, command.baseVertex, command.vertexData.size(), target->Width(), target->Height());
            }
            while (glGetError() != GL_NO_ERROR) {}
        } else {
            stats.executed++;
        }
        TraceDraw(command, "done");
    }
}
