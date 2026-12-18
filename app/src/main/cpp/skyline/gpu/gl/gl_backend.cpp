// SPDX-License-Identifier: MPL-2.0

#include <chrono>
#include <cstring>
#include <GLES3/gl32.h>
#include <common.h>
#include <soc/gm20b/channel.h>
#include <gpu/interconnect/maxwell_3d/packed_pipeline_state.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <gpu/interconnect/fermi_2d.h>
#include "gl_command_queue.h"
#include "gl_texture_cache.h"
#include "gl_render_target_cache.h"
#include "gl_shader_test.h"
#include "gl_caps.h"
#include "gl_draw.h"
#include "gl_backend.h"

namespace skyline::gpu::gl {
    GlStats &GlStats::Get() {
        static GlStats stats;
        return stats;
    }

    void GlStats::Tick() {
        auto nowMs{std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
        auto last{lastReportMs.load(std::memory_order_relaxed)};
        if (nowMs - last < 1000 || !lastReportMs.compare_exchange_strong(last, nowMs))
            return;

        auto take{[](std::atomic<u64> &counter) { return counter.exchange(0); }};
        LOGINF("OpenGL ES backend, last second: draws {} (indexed {}, indirect {}, instanced {}, transform feedback {}), clears {} (color {}, depth {}, stencil {}), blits {} (resolve {}), DMA copies {} ({} bytes), DMA clears {}, "
               "inline uploads {} ({} bytes), compute dispatches {}, queries {}, counter resets {}, constant buffer loads {} ({} words)",
               take(draws), take(indexedDraws), take(indirectDraws), take(instancedDraws), take(transformFeedbackDraws),
               take(clears), take(colorClears), take(depthClears), take(stencilClears),
               take(blits), take(resolveBlits),
               take(dmaCopies), take(dmaCopyBytes), take(dmaClears),
               take(uploads), take(uploadBytes),
               take(dispatches), take(queries), take(counterResets),
               take(constantBufferLoads), take(constantBufferWords));
    }

    bool GlMaxwell3D::ReadGuest(u64 address, size_t size, u8 *out) {
        if (!size)
            return true;

        auto mappings{channelCtx.asCtx->gmmu.TranslateRange(address, size)};
        size_t copied{};
        for (const auto &mapping : mappings) {
            if (mapping.data() == nullptr)
                return false;

            size_t chunk{std::min<size_t>(mapping.size(), size - copied)};
            std::memcpy(out + copied, mapping.data(), chunk);
            copied += chunk;
        }
        return copied == size;
    }

    void GlMaxwell3D::LoadConstantBuffer(span<u32> data, u32 offset) {
        auto &stats{GlStats::Get()};
        stats.constantBufferLoads++;
        stats.constantBufferWords += data.size();
        stats.Tick();

        // The guest writes into the constant buffer that the selector points to. The writes go to a copy of the constant buffer (made from the guest memory the first time) because the draws that
        // follow have to see them, and the Vulkan interconnect may be keeping them out of the guest memory
        u64 address{u64{registers.constantBufferSelector.address}};
        size_t bytes{data.size_bytes()};
        if (!address || !bytes || static_cast<size_t>(offset) + bytes > DrawUniformBlockSize)
            return;

        auto image{constantBufferImages.find(address)};
        if (image == constantBufferImages.end()) {
            if (constantBufferImages.size() >= 512)
                constantBufferImages.clear(); // The ones that are still bound are made again the next time they're written

            size_t size{std::clamp<size_t>(std::max<size_t>(registers.constantBufferSelector.size, offset + bytes), 16, DrawUniformBlockSize)};
            std::vector<u8> contents(size);
            while (size >= 16 && !ReadGuest(address, size, contents.data()))
                size /= 2; // The selector size is often the default (64 KB) and bigger than the mapping
            if (size < 16)
                std::fill(contents.begin(), contents.end(), 0);
            image = constantBufferImages.emplace(address, std::move(contents)).first;
        }

        auto &contents{image->second};
        if (contents.size() < offset + bytes)
            contents.resize(offset + bytes);
        std::memcpy(contents.data() + offset, data.data(), bytes);
    }

    void GlMaxwell3D::BindConstantBuffer(ShaderStage stage, u32 index, bool enable) {
        GlStats::Get().Tick();

        auto stageIndex{static_cast<size_t>(stage)};
        if (stageIndex >= engine::ShaderStageCount || index >= engine::ShaderStageConstantBufferCount)
            return;

        auto &bound{boundConstantBuffers[stageIndex][index]};
        if (enable)
            bound = {true, u64{registers.constantBufferSelector.address}, static_cast<u32>(registers.constantBufferSelector.size)};
        else
            bound = {};
    }

    std::shared_ptr<const std::vector<u8>> GlMaxwell3D::CaptureConstantBuffer(u32 stage, u32 index) {
        const auto &bound{boundConstantBuffers[stage][index]};
        if (!bound.bound || !bound.address)
            return nullptr;

        std::vector<u8> contents;
        if (auto image{constantBufferImages.find(bound.address)}; image != constantBufferImages.end()) {
            contents = image->second;
        } else {
            size_t size{std::clamp<size_t>(bound.size ? bound.size : DrawUniformBlockSize, 16, DrawUniformBlockSize)};
            contents.resize(size);
            while (size >= 16 && !ReadGuest(bound.address, size, contents.data()))
                size /= 2; // The size of the selector is often more than what is mapped
            if (size < 16)
                return nullptr;
            contents.resize(size);
        }

        auto &last{capturedConstantBuffers[stage][index]};
        if (last && *last == contents)
            return last;

        last = std::make_shared<const std::vector<u8>>(std::move(contents));
        return last;
    }

    void GlMaxwell3D::DisableQuickConstantBufferBind() {}

    namespace {
        // The raw values of the blend registers are the OpenGL enums (with a bit set that tells them apart) or the Direct3D ones
        u32 ConvertBlendOp(engine::BlendOp op) {
            switch (op) {
                case engine::BlendOp::OglFuncSubtract:
                case engine::BlendOp::D3DSubtract:
                    return GL_FUNC_SUBTRACT;
                case engine::BlendOp::OglFuncReverseSubtract:
                case engine::BlendOp::D3DRevSubtract:
                    return GL_FUNC_REVERSE_SUBTRACT;
                case engine::BlendOp::OglMin:
                case engine::BlendOp::D3DMin:
                    return GL_MIN;
                case engine::BlendOp::OglMax:
                case engine::BlendOp::D3DMax:
                    return GL_MAX;
                default:
                    return GL_FUNC_ADD;
            }
        }

        u32 ConvertBlendCoeff(engine::BlendCoeff coeff) {
            u32 raw{static_cast<u32>(coeff)};
            if (raw >= 0x4000) {
                switch (raw) {
                    case 0xC900: // Dual source blending: GL_SRC1_COLOR_EXT, GL_ONE_MINUS_SRC1_COLOR_EXT, GL_SRC1_ALPHA_EXT and GL_ONE_MINUS_SRC1_ALPHA_EXT with GL_EXT_blend_func_extended, otherwise ONE
                        return GlCapabilities::Get().blendFuncExtended ? 0x88F9U : static_cast<u32>(GL_ONE);
                    case 0xC901:
                        return GlCapabilities::Get().blendFuncExtended ? 0x88FAU : static_cast<u32>(GL_ONE);
                    case 0xC902:
                        return GlCapabilities::Get().blendFuncExtended ? 0x8589U : static_cast<u32>(GL_ONE);
                    case 0xC903:
                        return GlCapabilities::Get().blendFuncExtended ? 0x88FBU : static_cast<u32>(GL_ONE);
                    default:
                        return raw & ~0x4000U; // 0x4300 is GL_SRC_COLOR (0x0300), 0xC001 is GL_CONSTANT_COLOR (0x8001)...
                }
            }

            switch (raw) {
                case 0x1:
                    return GL_ZERO;
                case 0x2:
                    return GL_ONE;
                case 0x3:
                    return GL_SRC_COLOR;
                case 0x4:
                    return GL_ONE_MINUS_SRC_COLOR;
                case 0x5:
                    return GL_SRC_ALPHA;
                case 0x6:
                    return GL_ONE_MINUS_SRC_ALPHA;
                case 0x7:
                    return GL_DST_ALPHA;
                case 0x8:
                    return GL_ONE_MINUS_DST_ALPHA;
                case 0x9:
                    return GL_DST_COLOR;
                case 0xA:
                    return GL_ONE_MINUS_DST_COLOR;
                case 0xB:
                    return GL_SRC_ALPHA_SATURATE;
                case 0xE:
                    return GL_CONSTANT_COLOR;
                case 0xF:
                    return GL_ONE_MINUS_CONSTANT_COLOR;
                default:
                    return GL_ONE;
            }
        }
    }

    namespace {
        u32 ConvertCompare(engine::CompareFunc func) {
            u32 raw{static_cast<u32>(func)};
            if (raw >= 0x200)
                return raw; // The OpenGL values are the OpenGL ES ones (GL_NEVER is 0x200)
            if (raw >= 1 && raw <= 8)
                return 0x200 + raw - 1;
            return GL_ALWAYS;
        }

        u32 ConvertStencilOp(engine::StencilOps::Op op) {
            using Op = engine::StencilOps::Op;
            switch (op) {
                case Op::OglZero:
                case Op::D3DZero:
                    return GL_ZERO;
                case Op::OglReplace:
                case Op::D3DReplace:
                    return GL_REPLACE;
                case Op::OglIncrSat:
                case Op::D3DIncrSat:
                    return GL_INCR;
                case Op::OglDecrSat:
                case Op::D3DDecrSat:
                    return GL_DECR;
                case Op::OglInvert:
                case Op::D3DInvert:
                    return GL_INVERT;
                case Op::OglIncr:
                case Op::D3DIncr:
                    return GL_INCR_WRAP;
                case Op::OglDecr:
                case Op::D3DDecr:
                    return GL_DECR_WRAP;
                default:
                    return GL_KEEP;
            }
        }
    }

    bool GlMaxwell3D::MakeColorTargetGuest(u32 targetIndex, GuestTexture &guest) {
        const auto &target{registers.colorTargets[registers.ctSelect[targetIndex]]};
        if (target.format == engine::ColorTarget::Format::Disabled)
            return false;

        {
            auto packed{std::make_unique<gpu::interconnect::maxwell3d::PackedPipelineState>()};
            packed->SetColorRenderTargetFormat(0, target.format);
            guest.format = packed->GetColorRenderTargetFormat(0);
        }
        guest.aspect = vk::ImageAspectFlagBits::eColor;
        guest.baseArrayLayer = target.layerOffset;

        bool thirdDimensionDefinesArraySize{target.memory.thirdDimensionControl == engine::TargetMemory::ThirdDimensionControl::ThirdDimensionDefinesArraySize};
        guest.layerCount = thirdDimensionDefinesArraySize ? target.thirdDimension : 1;
        guest.viewType = target.thirdDimension > 1 ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D;

        u32 depth{thirdDimensionDefinesArraySize ? 1U : target.thirdDimension};
        if (target.memory.layout == engine::TargetMemory::Layout::Pitch) {
            guest.dimensions = texture::Dimensions{target.width / guest.format->bpb, target.height, depth};
            guest.tileConfig = texture::TileConfig{.mode = texture::TileMode::Pitch, .pitch = target.width};
        } else {
            guest.dimensions = texture::Dimensions{target.width, target.height, depth};
            guest.tileConfig = texture::TileConfig{.mode = texture::TileMode::Block, .blockHeight = target.memory.BlockHeight(), .blockDepth = target.memory.BlockDepth()};
        }
        guest.layerStride = (guest.baseArrayLayer > 1 || guest.layerCount > 1) ? target.ArrayPitch() : 0;

        auto mappings{channelCtx.asCtx->gmmu.TranslateRange(target.offset, guest.GetSize())};
        guest.mappings.assign(mappings.begin(), mappings.end());
        if (!guest.MappingsValid())
            return false;

        if (guest.tileConfig.mode == texture::TileMode::Block) {
            // The dimensions of a render target are aligned to the block linear layout and the surface clip has the unaligned ones, the texture is created with the unaligned ones when the layout is the same
            u32 underlyingLayerSize{guest.CalculateLayerSize()};
            texture::Dimensions underlyingDimensions{guest.dimensions};
            guest.dimensions = texture::Dimensions{static_cast<u32>(registers.surfaceClip.horizontal.width + registers.surfaceClip.horizontal.x), static_cast<u32>(registers.surfaceClip.vertical.height + registers.surfaceClip.vertical.y), guest.dimensions.depth};
            if (guest.CalculateLayerSize() != underlyingLayerSize)
                guest.dimensions = underlyingDimensions;
        }

        return true;
    }

    void GlMaxwell3D::Clear(ClearSurface &clearSurface) {
        auto &stats{GlStats::Get()};
        stats.clears++;
        bool clearsColor{clearSurface.rEnable || clearSurface.gEnable || clearSurface.bEnable || clearSurface.aEnable};
        if (clearsColor)
            stats.colorClears++;
        if (clearSurface.zEnable)
            stats.depthClears++;
        if (clearSurface.stencilEnable)
            stats.stencilClears++;
        stats.Tick();

        bool clearsDepthStencil{clearSurface.zEnable || clearSurface.stencilEnable};
        if (!clearsColor && !clearsDepthStencil)
            return;

        // The rectangle of the clear is the surface clip, cut by what the clear is told to respect (the same as the Vulkan interconnect does)
        i32 left{registers.surfaceClip.horizontal.x}, top{registers.surfaceClip.vertical.y};
        i32 right{left + registers.surfaceClip.horizontal.width}, bottom{top + registers.surfaceClip.vertical.height};
        auto intersect{[&](i32 otherLeft, i32 otherTop, i32 otherRight, i32 otherBottom) {
            left = std::max(left, otherLeft);
            top = std::max(top, otherTop);
            right = std::min(right, otherRight);
            bottom = std::min(bottom, otherBottom);
        }};

        const auto &control{registers.clearSurfaceControl};
        if (control.useClearRect)
            intersect(registers.clearRect.horizontal.xMin, registers.clearRect.vertical.yMin, registers.clearRect.horizontal.xMax, registers.clearRect.vertical.yMax);
        if (control.useScissor0 && registers.scissor0.enable)
            intersect(registers.scissor0.horizontal.xMin, registers.scissor0.vertical.yMin, registers.scissor0.horizontal.xMax, registers.scissor0.vertical.yMax);
        if (control.useViewportClip0)
            intersect(registers.viewportClip0.horizontal.x0, registers.viewportClip0.vertical.y0, registers.viewportClip0.horizontal.x0 + registers.viewportClip0.horizontal.width, registers.viewportClip0.vertical.y0 + registers.viewportClip0.vertical.height);
        if (right <= left || bottom <= top)
            return;

        // The render targets that the clear is for: the color one is described the way the Vulkan interconnect does (see ColorRenderTargetState::Flush), the depth one is what the Vulkan interconnect
        // just used for its own clear
        struct ClearParameters {
            i32 x, y, width, height;
            bool red, green, blue, alpha;
            bool color, depth, stencil;
            float depthValue;
            u32 stencilValue;
        } parameters{left, top, right - left, bottom - top, clearSurface.rEnable, clearSurface.gEnable, clearSurface.bEnable, clearSurface.aEnable,
                     clearsColor, clearSurface.zEnable != 0, clearSurface.stencilEnable != 0, registers.zClearValue, registers.stencilClearValue};

        GuestTexture colorGuest{};
        if (clearsColor && !MakeColorTargetGuest(clearSurface.mrtSelect, colorGuest))
            parameters.color = false;

        GuestTexture depthGuest{};
        bool hasDepth{clearsDepthStencil && GetPublishedDepthTarget(depthGuest)};
        if (!hasDepth) {
            parameters.depth = false;
            parameters.stencil = false;
        }
        if (!parameters.color && !hasDepth)
            return;

        std::array<float, 4> color;
        std::memcpy(color.data(), registers.colorClearValue.data(), sizeof(color));

        // What the clears do, the first different ones (the log says the color of the clears, which tells if a black image is a clear or a draw)
        {
            static std::vector<std::array<u32, 6>> loggedClears;
            std::array<u32, 6> key{};
            std::memcpy(key.data(), color.data(), sizeof(color));
            key[4] = parameters.color ? (colorGuest.format ? static_cast<u32>(colorGuest.format->vkFormat) : 1U) : 0U;
            key[5] = (parameters.depth ? 1U : 0U) | (parameters.stencil ? 2U : 0U) | (hasDepth && depthGuest.format ? static_cast<u32>(depthGuest.format->vkFormat) << 2 : 0U);
            if (loggedClears.size() < 24 && std::ranges::find(loggedClears, key) == loggedClears.end()) {
                loggedClears.push_back(key);
                LOGINF("OpenGL ES clear: color {} ({:.3f}, {:.3f}, {:.3f}, {:.3f}) on {}x{} {}, depth {} ({:.3f}) and stencil {} ({}) on {}", parameters.color ? "cleared" : "not cleared", color[0], color[1], color[2], color[3],
                       colorGuest.dimensions.width, colorGuest.dimensions.height, colorGuest.format ? vk::to_string(colorGuest.format->vkFormat) : std::string{"no target"}, parameters.depth ? "cleared" : "kept", parameters.depthValue,
                       parameters.stencil ? "cleared" : "kept", parameters.stencilValue, hasDepth && depthGuest.format ? vk::to_string(depthGuest.format->vkFormat) : std::string{"no depth target"});
            }
        }

        GlCommandQueue::Get().Push([colorGuest = std::move(colorGuest), depthGuest = std::move(depthGuest), color, parameters](GlRenderContext &context) {
            TraceCommand("clear");
            glEnable(GL_SCISSOR_TEST);
            glScissor(parameters.x, parameters.y, parameters.width, parameters.height); // The rows of a guest texture are stored from the top, the same as the rows of the framebuffer of the texture, so the rectangle is used as it is

            if (parameters.color) {
                if (auto *texture{context.renderTargets.FindOrCreate(colorGuest)}) {
                    context.renderTargets.NoteUse(texture, GlRenderTargetCache::Use::Clear);
                    GLuint framebuffer{context.renderTargets.Framebuffer(*texture)};
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
                    glColorMask(parameters.red, parameters.green, parameters.blue, parameters.alpha);
                    glClearBufferfv(GL_COLOR, 0, color.data());
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                }
            }

            if (parameters.depth || parameters.stencil) {
                if (auto *texture{context.renderTargets.FindOrCreate(depthGuest)}) {
                    context.renderTargets.NoteUse(texture, GlRenderTargetCache::Use::Clear);
                    GLuint framebuffer{context.renderTargets.Framebuffer(nullptr, texture)};
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
                    bool hasStencil{texture->Format().depthStencil == 2};
                    // The clears follow the write masks, a draw may have left them closed
                    glDepthMask(GL_TRUE);
                    glStencilMask(0xFFFFFFFFU);
                    GLint stencilValue{static_cast<GLint>(parameters.stencilValue & 0xFF)};
                    if (parameters.depth && parameters.stencil && hasStencil) {
                        glClearBufferfi(GL_DEPTH_STENCIL, 0, parameters.depthValue, stencilValue);
                    } else {
                        if (parameters.depth)
                            glClearBufferfv(GL_DEPTH, 0, &parameters.depthValue);
                        if (parameters.stencil && hasStencil)
                            glClearBufferiv(GL_STENCIL, 0, &stencilValue);
                    }
                }
            }

            glDisable(GL_SCISSOR_TEST);
        });
    }

    void GlMaxwell3D::Draw(DrawTopology topology, bool transformFeedbackEnable, bool indexed, u32 count, u32 first, u32 instanceCount, u32 vertexOffset, u32 firstInstance, span<u32> hostIndices) {
        auto &stats{GlStats::Get()};
        stats.draws++;
        if (indexed)
            stats.indexedDraws++;
        if (instanceCount > 1)
            stats.instancedDraws++;
        if (transformFeedbackEnable)
            stats.transformFeedbackDraws++;
        stats.Tick();

        RecordDraw(topology, transformFeedbackEnable, indexed, count, first, instanceCount, vertexOffset, firstInstance, hostIndices);
    }

    void GlMaxwell3D::RecordDraw(DrawTopology topology, bool transformFeedbackEnable, bool indexed, u32 count, u32 first, u32 instanceCount, u32 vertexOffset, u32 firstInstance, span<u32> hostIndices) {
        auto &drawStats{GlDrawStats::Get()};
        drawStats.queued++;

        // The Vulkan interconnect chose the pipeline for this draw right before (see PublishPipelineLayout)
        const GlPipelineLayout &layout{GetPublishedPipelineLayout()};
        if (!layout.pipelineId) {
            drawStats.noPipeline++;
            return;
        }
        if (transformFeedbackEnable) {
            drawStats.transformFeedback++;
            return;
        }

        // The indices of the vertices of the draw (the final element of every vertex), for the conversions of the primitives below
        auto gatherIndices{[&](std::vector<u32> &source) -> bool {
            source.clear();
            if (!hostIndices.empty()) {
                source.assign(hostIndices.data(), hostIndices.data() + hostIndices.size());
            } else if (indexed) {
                u32 size;
                switch (registers.indexBuffer.indexSize) {
                    case engine::IndexBuffer::IndexSize::OneByte:
                        size = 1;
                        break;
                    case engine::IndexBuffer::IndexSize::TwoBytes:
                        size = 2;
                        break;
                    default:
                        size = 4;
                        break;
                }

                std::vector<u8> raw(static_cast<size_t>(count) * size);
                if (!ReadGuest(u64{registers.indexBuffer.address} + static_cast<u64>(first) * size, raw.size(), raw.data())) {
                    drawStats.unmappedMemory++;
                    return false;
                }
                source.resize(count);
                for (u32 i{}; i < count; i++) {
                    u32 value{};
                    std::memcpy(&value, raw.data() + static_cast<size_t>(i) * size, size);
                    source[i] = value;
                }
            } else {
                source.resize(count);
                for (u32 i{}; i < count; i++)
                    source[i] = first + i;
            }
            if (!hostIndices.empty() || indexed)
                for (auto &value : source)
                    value = static_cast<u32>(static_cast<i64>(value) + static_cast<i32>(vertexOffset));
            return true;
        }};

        // After a conversion the draw is an indexed draw of the vertices that the indices name
        std::vector<u32> convertedIndices;
        auto useConvertedIndices{[&](DrawTopology newTopology) {
            topology = newTopology;
            indexed = true;
            count = static_cast<u32>(convertedIndices.size());
            first = 0;
            vertexOffset = 0;
            hostIndices = span<u32>(convertedIndices.data(), convertedIndices.size());
        }};

        // Quads, quad strips and polygons have no OpenGL ES primitive: they are drawn as triangles with indices that are made here
        if (topology == DrawTopology::Quads || topology == DrawTopology::QuadStrip || topology == DrawTopology::Polygon) {
            if (count > (1U << 20)) {
                drawStats.tooLarge++;
                return;
            }

            std::vector<u32> source;
            if (!gatherIndices(source))
                return;

            if (topology == DrawTopology::Quads) {
                for (size_t i{}; i + 3 < source.size(); i += 4)
                    for (size_t index : {0, 1, 2, 0, 2, 3})
                        convertedIndices.push_back(source[i + index]);
            } else if (topology == DrawTopology::QuadStrip) {
                for (size_t i{}; i + 3 < source.size(); i += 2)
                    for (size_t index : {0, 1, 3, 0, 3, 2})
                        convertedIndices.push_back(source[i + index]);
            } else {
                for (size_t i{1}; i + 1 < source.size(); i++) {
                    convertedIndices.push_back(source[0]);
                    convertedIndices.push_back(source[i]);
                    convertedIndices.push_back(source[i + 1]);
                }
            }

            if (convertedIndices.empty())
                return;
            useConvertedIndices(DrawTopology::Triangles);
            drawStats.convertedQuadDraws++;
        }

        // The polygon mode: OpenGL ES can only fill the polygons, so the triangles are drawn as lines (their edges) or as points (their vertices) with indices that are made here
        // With GL_NV_polygon_mode the driver draws the polygons as lines or points itself
        u8 nativePolygonMode{};
        if (layout.polygonMode != 0 && GlCapabilities::Get().polygonMode)
            nativePolygonMode = layout.polygonMode;
        else if (layout.polygonMode != 0 && (topology == DrawTopology::Triangles || topology == DrawTopology::TriangleStrip || topology == DrawTopology::TriangleFan)) {
            if (count > (1U << 20)) {
                drawStats.tooLarge++;
                return;
            }

            std::vector<u32> source;
            if (!gatherIndices(source))
                return;

            // The triangles of the draw
            std::vector<u32> triangles;
            if (topology == DrawTopology::Triangles) {
                triangles = std::move(source);
                triangles.resize(triangles.size() / 3 * 3);
            } else if (topology == DrawTopology::TriangleStrip) {
                for (size_t i{}; i + 2 < source.size(); i++) {
                    triangles.push_back(source[i]);
                    triangles.push_back(source[i + 1]);
                    triangles.push_back(source[i + 2]);
                }
            } else {
                for (size_t i{1}; i + 1 < source.size(); i++) {
                    triangles.push_back(source[0]);
                    triangles.push_back(source[i]);
                    triangles.push_back(source[i + 1]);
                }
            }

            convertedIndices.clear();
            if (layout.polygonMode == 1) {
                for (size_t i{}; i + 2 < triangles.size(); i += 3) {
                    convertedIndices.push_back(triangles[i]);
                    convertedIndices.push_back(triangles[i + 1]);
                    convertedIndices.push_back(triangles[i + 1]);
                    convertedIndices.push_back(triangles[i + 2]);
                    convertedIndices.push_back(triangles[i + 2]);
                    convertedIndices.push_back(triangles[i]);
                }
            } else {
                convertedIndices = std::move(triangles);
                std::ranges::sort(convertedIndices);
                convertedIndices.erase(std::unique(convertedIndices.begin(), convertedIndices.end()), convertedIndices.end()); // A vertex is a point once
            }

            if (convertedIndices.empty())
                return;
            useConvertedIndices(layout.polygonMode == 1 ? DrawTopology::Lines : DrawTopology::Points);
            drawStats.polygonModeDraws++;
        }

        u32 mode{ToGlPrimitiveMode(static_cast<u32>(topology))};
        if (mode == 0xFFFFFFFFU) {
            drawStats.unsupportedTopology++;
            return;
        }

        auto command{std::make_shared<GlDrawCommand>()};
        command->pipelineId = layout.pipelineId;
        command->nativePolygonMode = nativePolygonMode;
        command->mode = mode;
        // The color render targets by slot (a slot that has no render target, or one that isn't mapped, stays empty)
        u32 colorSlots{std::min<u32>(registers.ctSelect.count, 8)};
        for (u32 i{}; i < colorSlots; i++) {
            if (MakeColorTargetGuest(i, command->colorTargets[i])) {
                command->hasColorTarget[i] = true;
                command->colorTargetCount = i + 1;
            }
        }

        // The viewport, converted the way the Vulkan interconnect does (see ConvertViewport): the guest uses an origin at the lower left and the Vulkan viewport is flipped to match, which is a negative height
        {
            const auto &viewport{registers.viewport0};
            float x, y, width, height;
            command->minDepth = 0.0f;
            command->maxDepth = 1.0f;
            if (!registers.viewportScaleOffsetEnable || viewport.scaleX == 0.0f || viewport.scaleY == 0.0f) {
                x = static_cast<float>(registers.surfaceClip.horizontal.x);
                y = static_cast<float>(registers.surfaceClip.vertical.y);
                width = registers.surfaceClip.horizontal.width ? static_cast<float>(registers.surfaceClip.horizontal.width) : 1.0f;
                height = registers.surfaceClip.vertical.height ? static_cast<float>(registers.surfaceClip.vertical.height) : 1.0f;
            } else {
                x = viewport.offsetX - viewport.scaleX;
                width = viewport.scaleX * 2.0f;
                y = viewport.offsetY - viewport.scaleY;
                height = viewport.scaleY * 2.0f;

                using CoordinateSwizzle = engine::Viewport::CoordinateSwizzle;
                if ((viewport.swizzle.y == CoordinateSwizzle::NegY) != (registers.windowOrigin.lowerLeft != 0)) {
                    y += height;
                    height = -height;
                }

                command->minDepth = std::clamp(registers.viewportClip0.minZ, 0.0f, 1.0f);
                command->maxDepth = std::clamp(registers.viewportClip0.maxZ, 0.0f, 1.0f);
                if (viewport.scaleZ < 0.0f)
                    std::swap(command->minDepth, command->maxDepth);
            }

            // OpenGL ES can't have a negative height: the rows are the same ones and the flip is done by the clip control
            command->flipY = height < 0.0f;
            if (height < 0.0f) {
                y += height;
                height = -height;
            }
            if (width < 0.0f) {
                x += width;
                width = -width;
            }
            command->viewportX = static_cast<i32>(std::lround(x));
            command->viewportY = static_cast<i32>(std::lround(y));
            command->viewportWidth = static_cast<i32>(std::lround(width));
            command->viewportHeight = static_cast<i32>(std::lround(height));
        }

        // The blend state and the color write mask of every color render target
        for (u32 i{}; i < command->colorTargetCount; i++) {
            bool perTarget{registers.blendStatePerTargetEnable != 0};
            bool separateAlpha{perTarget ? registers.blendPerTargets[i].seperateForAlpha : registers.blend.seperateForAlpha};
            auto colorOp{perTarget ? registers.blendPerTargets[i].colorOp : registers.blend.colorOp};
            auto colorSource{perTarget ? registers.blendPerTargets[i].colorSourceCoeff : registers.blend.colorSourceCoeff};
            auto colorDestination{perTarget ? registers.blendPerTargets[i].colorDestCoeff : registers.blend.colorDestCoeff};
            auto alphaOp{perTarget ? registers.blendPerTargets[i].alphaOp : registers.blend.alphaOp};
            auto alphaSource{perTarget ? registers.blendPerTargets[i].alphaSourceCoeff : registers.blend.alphaSourceCoeff};
            auto alphaDestination{perTarget ? registers.blendPerTargets[i].alphaDestCoeff : registers.blend.alphaDestCoeff};

            auto &blend{command->blends[i]};
            blend.enable = registers.blend.enable[i] != 0;
            blend.colorOp = ConvertBlendOp(colorOp);
            blend.colorSource = ConvertBlendCoeff(colorSource);
            blend.colorDestination = ConvertBlendCoeff(colorDestination);
            blend.alphaOp = separateAlpha ? ConvertBlendOp(alphaOp) : blend.colorOp;
            blend.alphaSource = separateAlpha ? ConvertBlendCoeff(alphaSource) : blend.colorSource;
            blend.alphaDestination = separateAlpha ? ConvertBlendCoeff(alphaDestination) : blend.colorDestination;

            const auto &write{registers.ctWrites[i]};
            command->colorMasks[i] = static_cast<u8>((write.rEnable ? 1 : 0) | (write.gEnable ? 2 : 0) | (write.bEnable ? 4 : 0) | (write.aEnable ? 8 : 0));
        }

        // The faces: the culling mode and which faces are the front ones come from the pipeline that the Vulkan interconnect chose (the Y flip of the shader is already applied to the front face)
        if (layout.cullMode) {
            command->cullEnable = true;
            command->cullFace = layout.cullMode == 3 ? GL_FRONT_AND_BACK : (layout.cullMode == 1 ? GL_FRONT : GL_BACK);
        }
        // The Vulkan front face is defined with a window that has the y axis pointing down (its polygon area has a minus sign), OpenGL ES with the y axis pointing up: the same triangle that is counter clockwise
        // for one is clockwise for the other
        command->frontFace = layout.frontFaceClockwise ? GL_CCW : GL_CW;
        command->primitiveRestart = layout.primitiveRestart;
        command->depthClampEnable = layout.depthClamp;
        command->patchSize = layout.patchSize;
        command->depthBiasEnable = layout.depthBias;
        command->depthBiasUnits = registers.depthBias / 2.0f; // The same as the Vulkan interconnect: half of the register
        command->depthBiasSlope = registers.slopeScaleDepthBias;
        command->blendConstants = registers.blendConsts;

        // The scissor of the first viewport (in the same window coordinates as the viewport)
        if (registers.scissor0.enable) {
            command->scissorEnable = true;
            command->scissorX = registers.scissor0.horizontal.xMin;
            command->scissorY = registers.scissor0.vertical.yMin;
            command->scissorWidth = std::max<i32>(static_cast<i32>(registers.scissor0.horizontal.xMax) - registers.scissor0.horizontal.xMin, 0);
            command->scissorHeight = std::max<i32>(static_cast<i32>(registers.scissor0.vertical.yMax) - registers.scissor0.vertical.yMin, 0);
        }

        // The depth render target and the depth and stencil state
        command->hasDepthTarget = GetPublishedDepthTarget(command->depthTarget);
        if (command->hasDepthTarget) {
            auto &state{command->depthStencil};
            state.depthTest = registers.depthTestEnable != 0;
            state.depthWrite = registers.depthWriteEnable != 0;
            state.depthFunction = ConvertCompare(registers.depthFunc);
            state.stencilTest = registers.stencilTestEnable != 0;

            const auto &frontOps{registers.stencilOps};
            state.front = {ConvertCompare(frontOps.func), registers.stencilValues.funcRef, registers.stencilValues.funcMask, registers.stencilValues.mask,
                           ConvertStencilOp(frontOps.fail), ConvertStencilOp(frontOps.zFail), ConvertStencilOp(frontOps.zPass)};
            if (registers.twoSidedStencilTestEnable) {
                const auto &backOps{registers.stencilBack};
                state.back = {ConvertCompare(backOps.func), registers.backStencilValues.funcRef, registers.backStencilValues.funcMask, registers.backStencilValues.mask,
                              ConvertStencilOp(backOps.fail), ConvertStencilOp(backOps.zFail), ConvertStencilOp(backOps.zPass)};
            } else {
                state.back = state.front;
            }
        }

        if (!command->colorTargetCount && !command->hasDepthTarget) {
            drawStats.noColorTarget++; // A draw to render targets that aren't mapped
            return;
        }

        // The textures that the shaders sample: the Vulkan interconnect bound them right before (see PublishTextureBinding)
        CopyPublishedTextures(command->textures);

        // The vertex attributes. The ones whose vertex stream isn't set up read nothing (they stay disabled)
        std::array<bool, DrawVertexStreamCount> streamUsed{};
        std::array<u32, DrawVertexStreamCount> streamEnd{}; //!< The end of the last attribute of a vertex of the stream (bytes from the start of the vertex)
        for (size_t i{}; i < DrawVertexAttributeCount; i++) {
            if (!MakeVertexAttribute(layout.attributes[i], command->attributes[i])) {
                drawStats.unsupportedAttribute++;
                return;
            }

            auto &attribute{command->attributes[i]};
            if (!attribute.enabled)
                continue;

            if (attribute.stream >= DrawVertexStreamCount) {
                attribute = {};
                continue;
            }

            const auto &guestStream{registers.vertexStreams[attribute.stream]};
            if (!layout.streams[attribute.stream].enabled || !guestStream.format.enable || u64{guestStream.location} == 0) {
                attribute = {};
                continue;
            }

            streamUsed[attribute.stream] = true;
            streamEnd[attribute.stream] = std::max(streamEnd[attribute.stream], static_cast<u32>(attribute.offset) + VertexAttributeBytes(layout.attributes[i]));
        }

        // The indices: they are copied (the data of the draw has to be the one of this moment) and they say which vertices the draw reads
        i64 firstVertexElement{static_cast<i64>(first)};
        u64 vertexElementCount{count};
        if (indexed) {
            u32 indexSize;
            u32 indexCount{count};
            u32 firstIndex{first};
            if (!hostIndices.empty()) {
                indexSize = sizeof(u32);
                indexCount = static_cast<u32>(hostIndices.size());
                firstIndex = 0;
                command->indexData.resize(hostIndices.size_bytes());
                std::memcpy(command->indexData.data(), hostIndices.data(), hostIndices.size_bytes());
            } else {
                switch (registers.indexBuffer.indexSize) {
                    case engine::IndexBuffer::IndexSize::OneByte:
                        indexSize = 1;
                        break;
                    case engine::IndexBuffer::IndexSize::TwoBytes:
                        indexSize = 2;
                        break;
                    default:
                        indexSize = 4;
                        break;
                }

                if (static_cast<u64>(indexCount) * indexSize > 64 * 1024 * 1024) {
                    drawStats.tooLarge++;
                    return;
                }

                command->indexData.resize(static_cast<size_t>(indexCount) * indexSize);
                if (!ReadGuest(u64{registers.indexBuffer.address} + static_cast<u64>(firstIndex) * indexSize, command->indexData.size(), command->indexData.data())) {
                    drawStats.unmappedMemory++;
                    return;
                }
            }

            command->indexed = true;
            command->indexType = indexSize == 1 ? GL_UNSIGNED_BYTE : indexSize == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
            command->count = indexCount;

            u32 minIndex{0xFFFFFFFFU}, maxIndex{};
            auto scan{[&]<typename T>() {
                const u8 *data{command->indexData.data()};
                for (u32 i{}; i < indexCount; i++) {
                    T value;
                    std::memcpy(&value, data + static_cast<size_t>(i) * sizeof(T), sizeof(T));
                    if (layout.primitiveRestart && value == static_cast<T>(~static_cast<T>(0)))
                        continue; // The restart index isn't a vertex
                    minIndex = std::min<u32>(minIndex, value);
                    maxIndex = std::max<u32>(maxIndex, value);
                }
            }};
            if (indexSize == 1)
                scan.operator()<u8>();
            else if (indexSize == 2)
                scan.operator()<u16>();
            else
                scan.operator()<u32>();

            if (!indexCount || minIndex > maxIndex) {
                minIndex = 0;
                maxIndex = 0;
            }

            // The vertex data starts at the lowest index of the draw (the indices are relative to the vertex offset of the draw), the base vertex of the draw moves the indices to it
            firstVertexElement = static_cast<i64>(static_cast<i32>(vertexOffset)) + minIndex;
            vertexElementCount = static_cast<u64>(maxIndex - minIndex) + 1;
            command->baseVertex = -static_cast<i32>(minIndex);
        } else {
            command->count = count;
        }
        command->instanceCount = instanceCount;

        // The vertices of every stream that is used: the ones the draw reads, from the guest memory as it is now
        constexpr size_t MaxVertexData{64 * 1024 * 1024};
        for (u32 i{}; i < DrawVertexStreamCount; i++) {
            if (!streamUsed[i])
                continue;

            const auto &guestStream{registers.vertexStreams[i]};
            u32 stride{guestStream.format.stride};
            bool instanced{layout.streams[i].instanced};
            u32 divisor{instanced ? std::max<u32>(layout.streams[i].divisor, 1) : 0};

            i64 startElement;
            u64 elementCount;
            if (instanced) {
                startElement = static_cast<i64>(firstInstance / divisor);
                elementCount = (static_cast<u64>(firstInstance % divisor) + instanceCount + divisor - 1) / divisor; // The elements that the instances 'firstInstance' to 'firstInstance + instanceCount' read
            } else {
                startElement = firstVertexElement;
                elementCount = vertexElementCount;
            }
            if (startElement < 0) {
                drawStats.unmappedMemory++;
                return;
            }

            u64 bytes{stride ? (elementCount - 1) * stride + std::max<u32>(streamEnd[i], stride) : streamEnd[i]}; // A stride of 0 gives every vertex the same data
            if (!elementCount || command->vertexData.size() + bytes + 32 > MaxVertexData) {
                drawStats.tooLarge++;
                return;
            }

            size_t dataOffset{(command->vertexData.size() + 15) & ~static_cast<size_t>(15)};
            command->vertexData.resize(dataOffset + bytes + 16, 0); // The 16 bytes at the end are zeros: the last vertex can be read past the end of its stride
            u64 address{u64{guestStream.location} + static_cast<u64>(startElement) * stride};
            if (!ReadGuest(address, bytes, command->vertexData.data() + dataOffset)) {
                drawStats.unmappedMemory++;
                return;
            }

            // The attributes that have the red and blue channels swapped (OpenGL ES has no BGRA vertex format): the components are swapped in the copy, so the shader reads the channels the right way
            for (u32 a{}; a < DrawVertexAttributeCount; a++) {
                const auto &attribute{command->attributes[a]};
                if (!attribute.enabled || attribute.stream != i || !layout.attributes[a].swapRAndB || attribute.size < 3)
                    continue;

                u32 componentSize{};
                switch (attribute.type) {
                    case GL_BYTE:
                    case GL_UNSIGNED_BYTE:
                        componentSize = 1;
                        break;
                    case GL_SHORT:
                    case GL_UNSIGNED_SHORT:
                    case GL_HALF_FLOAT:
                        componentSize = 2;
                        break;
                    case GL_INT:
                    case GL_UNSIGNED_INT:
                    case GL_FLOAT:
                        componentSize = 4;
                        break;
                    default: // The packed formats keep their channels in one word
                        break;
                }
                if (!componentSize)
                    continue;

                u8 *element{command->vertexData.data() + dataOffset + attribute.offset};
                u64 count{stride ? elementCount : 1};
                for (u64 e{}; e < count; e++, element += stride)
                    for (u32 byte{}; byte < componentSize; byte++)
                        std::swap(element[byte], element[2 * componentSize + byte]);
            }

            auto &commandStream{command->streams[i]};
            commandStream.enabled = true;
            commandStream.guestAddress = address;
            commandStream.guestBytes = static_cast<u32>(bytes);
            commandStream.dataOffset = static_cast<u32>(dataOffset);
            commandStream.stride = stride;
            commandStream.divisor = divisor;
        }

        // The constant buffers that the shaders of the pipeline read, with the contents they have now
        if (auto uniformBuffers{GlShaderTest::Get().GetUniformBuffers(layout.pipelineId)}) {
            for (const auto &uniform : *uniformBuffers) {
                if (uniform.stage >= engine::ShaderStageCount || uniform.constantBuffer >= engine::ShaderStageConstantBufferCount)
                    continue;
                command->uniforms.push_back({uniform.binding, CaptureConstantBuffer(uniform.stage, uniform.constantBuffer)});
            }
        }

        GlCommandQueue::Get().Push([command = std::move(command)](GlRenderContext &context) {
            context.draws.Execute(context, *command);
        });
    }

    void GlMaxwell3D::DrawIndirect(DrawTopology topology, bool transformFeedbackEnable, bool indexed, span<u8> indirectBuffer, u32 count, u32 stride) {
        auto &stats{GlStats::Get()};
        stats.draws++;
        stats.indirectDraws++;
        stats.Tick();
    }

    void GlMaxwell3D::Query(IOVA address, CounterType type, std::optional<u64> timestamp) {
        GlStats::Get().queries++;
    }

    void GlMaxwell3D::ResetCounter(ClearReportType type) {
        GlStats::Get().counterResets++;
    }

    bool GlMaxwell3D::QueryPresentAtAddress(IOVA address) {
        return false;
    }

    void GlFermi2D::Blit(const Surface &srcSurface, const Surface &dstSurface, float srcRectX, float srcRectY, u32 dstRectWidth, u32 dstRectHeight, u32 dstRectX, u32 dstRectY, float duDx, float dvDy, SampleModeOrigin sampleOrigin, bool resolve, SampleModeFilter filter) {
        auto &stats{GlStats::Get()};
        stats.blits++;
        if (resolve)
            stats.resolveBlits++;
        stats.Tick();

        // Same as the Vulkan interconnect: the blit samples from the centre so the rectangle is adjusted when the origin is the corner
        float centredSrcRectX{sampleOrigin == SampleModeOrigin::Corner ? srcRectX - 0.5f : srcRectX};
        float centredSrcRectY{sampleOrigin == SampleModeOrigin::Corner ? srcRectY - 0.5f : srcRectY};

        u32 oobReadStart{static_cast<u32>(centredSrcRectX)};
        u32 oobReadWidth{static_cast<u32>(duDx * static_cast<float>(dstRectWidth))};

        auto [srcGuestTexture, srcWentOob]{interconnect::Fermi2D::GetGuestTexture(channelCtx, srcSurface, oobReadStart, oobReadWidth)};
        if (srcWentOob)
            centredSrcRectX = 0.0f;
        auto [dstGuestTexture, dstWentOob]{interconnect::Fermi2D::GetGuestTexture(channelCtx, dstSurface)};

        // A surface whose address isn't mapped is ignored, the hardware does the same
        auto isUnmapped{[](const GuestTexture &texture) {
            return texture.mappings.empty() || std::ranges::any_of(texture.mappings, [](const auto &mapping) { return mapping.data() == nullptr; });
        }};
        if (isUnmapped(srcGuestTexture) || isUnmapped(dstGuestTexture)) {
            LOGW("OpenGL ES backend: skipping a 2D blit that uses an unmapped surface");
            return;
        }

        // The source rectangle can be flipped (negative scale), glBlitFramebuffer flips when the end is before the start
        auto toInt{[](float value) { return static_cast<GLint>(std::lround(value)); }};
        struct BlitParameters {
            GLint srcX0, srcY0, srcX1, srcY1;
            GLint dstX0, dstY0, dstX1, dstY1;
            bool linear;
        } parameters{
            toInt(centredSrcRectX), toInt(centredSrcRectY), toInt(centredSrcRectX + duDx * static_cast<float>(dstRectWidth)), toInt(centredSrcRectY + dvDy * static_cast<float>(dstRectHeight)),
            static_cast<GLint>(dstRectX), static_cast<GLint>(dstRectY), static_cast<GLint>(dstRectX + dstRectWidth), static_cast<GLint>(dstRectY + dstRectHeight),
            filter == SampleModeFilter::Bilinear,
        };

        GlCommandQueue::Get().Push([src = std::move(srcGuestTexture), dst = std::move(dstGuestTexture), parameters](GlRenderContext &context) {
            TraceCommand("blit");
            // A format that the OpenGL ES backend doesn't handle is reported (once per format) and the blit is skipped, so the next unhandled thing shows up in the same log
            for (const auto *guest : {&src, &dst}) {
                if (!GetGlFormat(guest->format->vkFormat)) {
                    static std::vector<vk::Format> reported;
                    if (std::ranges::find(reported, guest->format->vkFormat) == reported.end()) {
                        reported.push_back(guest->format->vkFormat);
                        LOGINF("OpenGL ES backend: a 2D blit with the format {} is skipped, the format isn't handled yet", vk::to_string(guest->format->vkFormat));
                    }
                    return;
                }
            }

            // Errors of earlier commands would be taken for errors of the blit, so they are written to the log (once) and cleared
            if (auto stale{glGetError()}; stale != GL_NO_ERROR) {
                static bool reportedStale{};
                if (!std::exchange(reportedStale, true))
                    LOGW("OpenGL ES backend: error 0x{:X} was pending before a 2D blit (from an earlier command)", stale);
                while (glGetError() != GL_NO_ERROR) {}
            }

            // The destination is written by the GPU, so it is a render target. The source is one if the GPU wrote it before, otherwise its contents are the guest memory
            auto *dstTexture{context.renderTargets.FindOrCreate(dst)};
            auto *srcTexture{context.renderTargets.Find(src)};
            std::shared_ptr<GlTexture> uploadedSrc;
            if (!srcTexture) {
                uploadedSrc = context.textures.FindOrCreate(src);
                srcTexture = uploadedSrc.get();
            }
            if (!dstTexture || !srcTexture || srcTexture == dstTexture)
                return;

            // Describes the blit for the log of a failure or of a skip
            auto describe{[&]() {
                return fmt::format("source {}x{} {} (target 0x{:X}, {} level(s), {} layer(s)){} -> destination {}x{} {} (target 0x{:X}), source rectangle ({}, {}) to ({}, {}), destination rectangle ({}, {}) to ({}, {}), {}",
                                   srcTexture->Width(), srcTexture->Height(), vk::to_string(src.format->vkFormat), srcTexture->Target(), srcTexture->Levels(), srcTexture->Layers(), uploadedSrc ? " from the guest memory" : " render target",
                                   dstTexture->Width(), dstTexture->Height(), vk::to_string(dst.format->vkFormat), dstTexture->Target(),
                                   parameters.srcX0, parameters.srcY0, parameters.srcX1, parameters.srcY1, parameters.dstX0, parameters.dstY0, parameters.dstX1, parameters.dstY1, parameters.linear ? "linear" : "nearest");
            }};
            auto skip{[&](const char *reason) {
                static std::vector<std::string> reported;
                std::string message{fmt::format("{}: {}", reason, describe())};
                if (std::ranges::find(reported, reason) == reported.end() && reported.size() < 16) {
                    reported.push_back(reason);
                    LOGINF("OpenGL ES backend: a 2D blit is skipped, {}", message);
                }
            }};

            // glBlitFramebuffer wants both sides to be of the same kind (integer or not), and can't filter integers and 32-bit floats
            const auto &srcFormat{srcTexture->Format()}, &dstFormat{dstTexture->Format()};
            if (srcFormat.isInteger != dstFormat.isInteger)
                return skip("one side is an integer format and the other isn't");

            auto isFloat32{[](u32 internalFormat) { return internalFormat == GL_R32F || internalFormat == GL_RG32F || internalFormat == GL_RGBA32F; }};
            GLenum filter{parameters.linear && !srcFormat.isInteger && !isFloat32(srcFormat.internalFormat) ? static_cast<GLenum>(GL_LINEAR) : static_cast<GLenum>(GL_NEAREST)};

            // The framebuffers of the render targets are looked up first: making one binds the draw framebuffer
            GLuint dstFramebuffer{context.renderTargets.Framebuffer(*dstTexture)};
            GLuint srcFramebuffer{uploadedSrc ? 0 : context.renderTargets.Framebuffer(*srcTexture)};

            // A source that was uploaded has no framebuffer: a temporary one is made, with the layer of the array if the texture is one
            GLuint temporaryFramebuffer{};
            if (uploadedSrc) {
                glGenFramebuffers(1, &temporaryFramebuffer);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, temporaryFramebuffer);
                if (srcTexture->Target() == GL_TEXTURE_2D)
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTexture->Name(), 0);
                else
                    glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, srcTexture->Name(), 0, 0);

                if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                    glDeleteFramebuffers(1, &temporaryFramebuffer);
                    while (glGetError() != GL_NO_ERROR) {}
                    return skip("the source can't be read through a framebuffer");
                }
            } else {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFramebuffer);
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstFramebuffer);
            glReadBuffer(GL_COLOR_ATTACHMENT0);

            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(parameters.srcX0, parameters.srcY0, parameters.srcX1, parameters.srcY1,
                              parameters.dstX0, parameters.dstY0, parameters.dstX1, parameters.dstY1,
                              GL_COLOR_BUFFER_BIT, filter);

            auto error{glGetError()};
            if (temporaryFramebuffer) {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                glDeleteFramebuffers(1, &temporaryFramebuffer);
            }
            if (error != GL_NO_ERROR)
                throw exception("The OpenGL ES blit of a 2D engine copy failed with error 0x{:X}: {}", error, describe());
        });
    }

    void GlMaxwellDma::Copy(span<u8> dstMapping, span<u8> srcMapping) {
        auto &stats{GlStats::Get()};
        stats.dmaCopies++;
        stats.dmaCopyBytes += srcMapping.size();
        stats.Tick();

        // Done on the host, in the guest memory: the data is there for everything that reads it later (the OpenGL ES backend reads the guest memory when it needs a texture or a vertex)
        size_t size{std::min(dstMapping.size(), srcMapping.size())};
        if (size && dstMapping.data() && srcMapping.data()) {
            std::memmove(dstMapping.data(), srcMapping.data(), size);
            NoteGuestWrite(dstMapping.data(), size);
        }
    }

    void GlMaxwellDma::Clear(span<u8> mapping, u32 value) {
        GlStats::Get().dmaClears++;

        if (!mapping.data())
            return;
        auto *words{reinterpret_cast<u8 *>(mapping.data())};
        size_t size{mapping.size()};
        for (size_t i{}; i + sizeof(u32) <= size; i += sizeof(u32))
            std::memcpy(words + i, &value, sizeof(u32));
        NoteGuestWrite(mapping.data(), size);
    }

    void GlInline2Memory::Upload(IOVA dst, span<u8> src) {
        auto &stats{GlStats::Get()};
        stats.uploads++;
        stats.uploadBytes += src.size();
        stats.Tick();

        auto dstMappings{channelCtx.asCtx->gmmu.TranslateRange(dst, src.size())};
        size_t offset{};
        for (const auto &mapping : dstMappings) {
            size_t size{std::min<size_t>(mapping.size(), src.size() - offset)};
            if (mapping.data() == nullptr)
                break;
            std::memcpy(mapping.data(), src.data() + offset, size);
            NoteGuestWrite(mapping.data(), size);
            offset += size;
        }
    }

    bool GlKeplerCompute::ReadGuest(u64 address, size_t size, u8 *out) {
        if (!size)
            return true;

        auto mappings{channelCtx.asCtx->gmmu.TranslateRange(address, size)};
        size_t copied{};
        for (const auto &mapping : mappings) {
            if (mapping.data() == nullptr)
                return false;

            size_t chunk{std::min<size_t>(mapping.size(), size - copied)};
            std::memcpy(out + copied, mapping.data(), chunk);
            copied += chunk;
        }
        return copied == size;
    }

    void GlKeplerCompute::Dispatch(const QMD &qmd) {
        auto &stats{GlStats::Get()};
        stats.dispatches++;
        stats.Tick();

        u64 pipelineId{GetPublishedComputePipeline()};
        NoteComputeDispatch(pipelineId, qmd.ctaRasterWidth, qmd.ctaRasterHeight, qmd.ctaRasterDepth);
        if (!pipelineId)
            return;

        auto &drawStats{GlDrawStats::Get()};
        auto info{GlShaderTest::Get().GetComputeInfo(pipelineId)};
        if (!info || info->unsupportedResources) {
            drawStats.computeSkippedUnsupported++; // Textures, images, texel buffers and arrays of buffers aren't bound by the dispatch yet
            return;
        }

        auto command{std::make_shared<GlComputeCommand>()};
        command->pipelineId = pipelineId;
        command->gridX = qmd.ctaRasterWidth;
        command->gridY = qmd.ctaRasterHeight;
        command->gridZ = qmd.ctaRasterDepth;

        // The constant buffers of the dispatch: the ones the shader reads (see GlPipelineUniformBuffer), copied now
        auto constantBuffer{[&](u32 index) -> std::pair<u64, u32> {
            if (index >= 8 || !(qmd.constantBufferValid & (1U << index)))
                return {0, 0};
            return {qmd.constantBuffer[index].Address(), static_cast<u32>(qmd.constantBuffer[index].size)};
        }};

        if (auto uniforms{GlShaderTest::Get().GetUniformBuffers(pipelineId)}) {
            for (const auto &uniform : *uniforms) {
                if (uniform.constantBuffer >= 8)
                    continue;

                auto [address, size] = constantBuffer(uniform.constantBuffer);
                std::shared_ptr<const std::vector<u8>> data;
                if (address && size) {
                    std::vector<u8> contents(std::min<size_t>(size, DrawUniformBlockSize));
                    if (ReadGuest(address, contents.size(), contents.data())) {
                        auto &last{capturedConstantBuffers[uniform.constantBuffer]};
                        if (last && *last == contents) {
                            data = last;
                        } else {
                            last = std::make_shared<const std::vector<u8>>(std::move(contents));
                            data = last;
                        }
                    }
                }
                command->uniforms.push_back({uniform.binding, data});
            }
        }

        // The textures and the storage images that the Vulkan interconnect just bound for the dispatch
        CopyPublishedTextures(command->textures);
        CopyPublishedImages(command->images);

        // The storage buffers: their descriptors (address and size) are in a constant buffer; the memory is copied from the address rounded down to the alignment that the shader assumes
        constexpr size_t MaxStorageBytes{32 * 1024 * 1024};
        size_t totalBytes{};
        u64 alignmentMask{static_cast<u64>(info->alignment) - 1};
        for (const auto &buffer : info->storageBuffers) {
            auto [cbufAddress, cbufSize] = constantBuffer(buffer.cbufIndex);
            u8 descriptor[16]{};
            if (!cbufAddress || buffer.cbufOffset + sizeof(descriptor) > cbufSize || !ReadGuest(cbufAddress + buffer.cbufOffset, sizeof(descriptor), descriptor)) {
                drawStats.computeSkippedUnsupported++;
                return;
            }

            u64 address;
            u32 size;
            std::memcpy(&address, descriptor, sizeof(address));
            std::memcpy(&size, descriptor + 8, sizeof(size));

            u64 base{address & ~alignmentMask};
            size_t spanBytes{static_cast<size_t>(address - base) + size};
            totalBytes += spanBytes;
            if (totalBytes > MaxStorageBytes) {
                drawStats.computeSkippedTooLarge++;
                return;
            }

            GlComputeStorage storage;
            storage.binding = buffer.binding;
            storage.address = base;
            storage.written = buffer.written;
            storage.data.resize(spanBytes);
            if (spanBytes && !ReadGuest(base, spanBytes, storage.data.data()))
                std::fill(storage.data.begin(), storage.data.end(), 0); // Not mapped (or only partly): the shader reads zeros
            command->storage.push_back(std::move(storage));
        }

        GlCommandQueue::Get().Push([command = std::move(command)](GlRenderContext &context) {
            context.draws.ExecuteCompute(context, *command);
        });
    }
}
