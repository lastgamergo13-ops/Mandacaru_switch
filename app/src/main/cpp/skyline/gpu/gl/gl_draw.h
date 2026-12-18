// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <vector>
#include <common.h>
#include <gpu/texture/texture.h>
#include "gl_command_queue.h"

namespace skyline::gpu::interconnect {
    struct TextureSamplerControl;
}

namespace skyline::gpu::interconnect::maxwell3d {
    struct PackedPipelineState;
}

namespace skyline::gpu::gl {
    constexpr size_t DrawVertexStreamCount{16}; //!< Same as engine::VertexStreamCount
    constexpr size_t DrawVertexAttributeCount{32}; //!< Same as engine::VertexAttributeCount
    constexpr size_t DrawMaxUniformBindings{84}; //!< The uniform buffer bindings the OpenGL ES driver of the first test device has (GL_MAX_UNIFORM_BUFFER_BINDINGS), what is past this is skipped
    constexpr size_t DrawMaxTextureBindings{64}; //!< The textures a pipeline can sample (the texture units of the first test device are 32 for the fragment stage and 96 in total, what is past this is skipped)
    constexpr size_t DrawUniformBlockSize{65536}; //!< The size of the uniform blocks that the shader compiler declares (the biggest constant buffer of the guest), the buffers are always this big so a block is never bigger than its buffer

    /**
     * @brief What the OpenGL ES backend needs to know about the pipeline that the Vulkan interconnect chose for a draw (the pipeline is chosen by the Vulkan interconnect, the OpenGL ES backend runs
     *        after it for the same draw): the id of the pipeline and how the vertex attributes and the vertex streams are laid out
     * @note The Vulkan interconnect writes it right before the Vulkan draw and the OpenGL ES backend reads it right after, on the same thread (the thread of the guest GPU)
     */
    struct GlPipelineLayout {
        struct Attribute {
            bool active{}; //!< If the attribute has a source (a vertex stream)
            u8 stream{};
            u16 offset{};
            u8 componentBitWidths{}; //!< The value of engine::VertexAttribute::ComponentBitWidths
            u8 numericalType{}; //!< The value of engine::VertexAttribute::NumericalType
            bool swapRAndB{};
        };

        struct Stream {
            bool enabled{};
            bool instanced{}; //!< If it advances once per instance (every 'divisor' instances) and not once per vertex
            u32 divisor{};
        };

        u64 pipelineId{}; //!< 0 if the draw has no pipeline
        u8 cullMode{}; //!< The bits of VkCullModeFlags: 1 culls the front faces and 2 the back faces
        bool frontFaceClockwise{}; //!< With the flip of the Y axis of the shader already applied (see PackedPipelineState)
        bool primitiveRestart{};
        bool depthBias{}; //!< If the polygons get a depth offset
        bool depthClamp{};
        u8 polygonMode{}; //!< 0 fills the polygons, 1 draws their edges as lines and 2 their vertices as points (the values of vk::PolygonMode)
        u32 patchSize{}; //!< The control points of a patch
        std::array<Attribute, DrawVertexAttributeCount> attributes;
        std::array<Stream, DrawVertexStreamCount> streams;
    };

    /**
     * @brief A texture that a draw samples: the texture of the guest, how the shader sees its channels and the sampler of the guest
     */
    struct GlTextureBinding {
        u32 unit{}; //!< The texture unit of the sampler in the shader (the index of the combined image sampler in the pipeline, same order as the Vulkan descriptors)
        GuestTexture guest{};
        std::array<u8, 4> swizzle{}; //!< The channel that each of R, G, B and A reads, the values of vk::ComponentSwizzle (0 identity, 1 zero, 2 one, 3 R, 4 G, 5 B, 6 A)
        std::array<u32, 8> sampler{}; //!< The 32 bytes of the TextureSamplerControl of the guest
    };

    /**
     * @brief Called by the Vulkan interconnect when it starts to make the descriptors of a pipeline that has 'count' combined image samplers: the textures that were published before aren't valid anymore
     */
    void BeginPublishTextures(u32 count);

    /**
     * @brief A storage image of a compute shader: the texture of the guest that the image unit is bound to
     */
    struct GlImageBinding {
        u32 unit{};
        GuestTexture guest{};
        bool written{};
    };

    void BeginPublishImages(u32 count);
    void PublishImageBinding(u32 index, TextureView *view, bool written);
    void CopyPublishedImages(std::vector<GlImageBinding> &out);

    /**
     * @brief Called by the Vulkan interconnect for every combined image sampler it binds, 'index' is the index of the sampler in the pipeline
     */
    void PublishTextureBinding(u32 index, TextureView *view, const interconnect::TextureSamplerControl &control);

    /**
     * @brief Adds the textures that the Vulkan interconnect bound for the last draw to a draw of the OpenGL ES backend
     */
    void CopyPublishedTextures(std::vector<GlTextureBinding> &out);

    /**
     * @brief The blend state of the color render target 0 of a draw, in the terms of OpenGL ES
     */
    struct GlBlendState {
        bool enable{};
        u32 colorOp{}, alphaOp{}; //!< GLenums
        u32 colorSource{}, colorDestination{}, alphaSource{}, alphaDestination{}; //!< GLenums
    };

    /**
     * @brief Tells that the host wrote to the memory of the guest (a DMA copy, a clear by DMA, an inline upload): the textures that were made from that memory have to be uploaded again, the write isn't seen by the
     *        traps of the guest memory
     * @note Can be called from any thread
     */
    void NoteGuestWrite(const u8 *address, size_t size);

    /**
     * @return The memory that was written since the last call, for the presentation thread to give to the texture cache
     */
    std::vector<std::pair<const u8 *, size_t>> TakeGuestWrites();

    /**
     * @brief Called by the Vulkan interconnect when it has the pipeline of a compute dispatch (the id is the one that GlShaderTest knows the pipeline by)
     */
    void PublishComputePipeline(u64 pipelineId);

    /**
     * @return The pipeline of the compute dispatch that the Vulkan interconnect just prepared, 0 if there is none
     */
    u64 GetPublishedComputePipeline();

    /**
     * @brief Counts a compute dispatch, the report of GlDrawStats writes what dispatches there were (pipeline, grid size) to the log
     */
    void NoteComputeDispatch(u64 pipelineId, u32 gridX, u32 gridY, u32 gridZ);

    /**
     * @brief The depth render target that the Vulkan interconnect has for the draw or the clear that is running (nullptr for none): the guest texture of its view, it's what the OpenGL ES backend makes its depth render target from
     * @note Has to be called for every draw and every clear (with nullptr if there is no depth render target) so what an earlier draw published isn't used
     */
    void PublishDepthTarget(TextureView *view);

    /**
     * @return If the Vulkan interconnect published a depth render target, and it is copied to 'guest'
     */
    bool GetPublishedDepthTarget(GuestTexture &guest);

    /**
     * @brief The depth and stencil state of a draw, in the terms of OpenGL ES
     */
    struct GlDepthStencilState {
        struct Face {
            u32 function{}, reference{}, valueMask{}, writeMask{}; //!< function is a GLenum
            u32 fail{}, depthFail{}, pass{}; //!< The stencil operations, GLenums
        };

        bool depthTest{}, depthWrite{};
        u32 depthFunction{}; //!< A GLenum
        bool stencilTest{};
        Face front, back;
    };

    /**
     * @brief Called by the Vulkan interconnect after it chose the pipeline of a draw, 'packed' is the state of that pipeline (nullptr if the draw has no pipeline)
     */
    void PublishPipelineLayout(u64 pipelineId, const interconnect::maxwell3d::PackedPipelineState *packed);

    /**
     * @return The layout that was published by the last draw of the Vulkan interconnect on this thread
     */
    const GlPipelineLayout &GetPublishedPipelineLayout();

    /**
     * @brief What the presentation thread is doing, written to the log by the watchdog when no frame is presented for a while (a thread that is stuck inside the OpenGL ES driver leaves no other trace)
     * @note Only a few atomic writes, cheap enough to do for every draw
     */
    void TraceStage(const char *stage); //!< The step of the presentation of a frame (a string literal)
    void TraceDrain(u32 index, u32 total); //!< The command of the queue that is running
    void TraceCommand(const char *kind); //!< The kind of the command that is running (a string literal): "clear", "blit" or "draw"
    void TraceShader(u64 pipelineId, const char *step); //!< The pipeline whose shaders are being compiled or linked
    void TraceDraw(const struct GlDrawCommand &command, const char *step); //!< The draw that is running and what it's doing (a string literal)

    /**
     * @brief Writes what the presentation thread was doing to the log (called by the watchdog together with the GPU breadcrumbs)
     */
    void LogGlPresentTrace();

    /**
     * @brief Why the OpenGL ES backend couldn't run a draw, counted and written to the log with the draws that ran (so what is missing shows up in the first test)
     */
    class GlDrawStats {
      private:
        std::atomic<i64> lastReportMs{};

      public:
        std::atomic<u64> queued{}, executed{}, glErrors{};
        std::atomic<u64> noPipeline{}, noProgram{}, noColorTarget{}, unsupportedTopology{}, transformFeedback{}, unsupportedAttribute{}, unmappedMemory{}, tooLarge{};
        std::atomic<u64> uniformBuffersPast{};
        std::atomic<u64> flippedDraws{};
        std::atomic<u64> textureBindings{}, textureUnavailable{}, renderTargetTextures{};
        std::atomic<u64> computeExecuted{}, computeSkippedNoProgram{}, computeSkippedUnsupported{}, computeSkippedTooLarge{}, computeErrors{}, computeBytesRead{}, computeBytesWritten{};
        std::atomic<u64> relaxedRenderTargetTextures{}, textureMemoryMismatches{}; //!< Samples of a render target through another format, and samples of the memory of a render target that no render target matched
        std::atomic<u64> culledDraws{}, blendedDraws{}, depthTestedDraws{}, stencilTestedDraws{}, scissoredDraws{}, multiTargetDraws{}, depthOnlyDraws{}, depthBiasDraws{}, restartDraws{}, patchDraws{}, convertedQuadDraws{}, polygonModeDraws{};

        static GlDrawStats &Get();

        /**
         * @brief Writes the counters to the log if 5 seconds passed since the last report (they aren't reset: the numbers are the totals since the start)
         */
        void Report();
    };

    /**
     * @brief A vertex attribute of a draw, in the terms of OpenGL ES
     */
    struct GlVertexAttribute {
        bool enabled{};
        bool integer{}; //!< Uses glVertexAttribIFormat (the shader reads an integer)
        bool normalized{};
        u8 stream{};
        u8 size{}; //!< The amount of components (1 to 4)
        u16 offset{};
        u32 type{}; //!< A GLenum
    };

    struct GlVertexStream {
        bool enabled{};
        u64 guestAddress{}; //!< Where the data of the stream is in the memory of the guest and how many bytes of it were copied (what the compute shaders wrote is applied over the copy when the draw runs)
        u32 guestBytes{};
        u32 dataOffset{}; //!< Where the data of the stream starts in 'GlDrawCommand::vertexData'
        u32 stride{};
        u32 divisor{}; //!< 0 advances per vertex
    };

    struct GlUniformData {
        u32 binding;
        std::shared_ptr<const std::vector<u8>> data; //!< The contents of the constant buffer when the draw was recorded (the same pointer for the same contents)
    };

    /**
     * @brief A draw with everything it reads from the guest already copied: the commands of the OpenGL ES backend run when a frame is presented, so the guest memory can't be read then (it changed)
     */
    struct GlDrawCommand {
        u64 pipelineId{};
        std::array<GuestTexture, 8> colorTargets{}; //!< The color render targets by slot (the ones that have 'hasColorTarget')
        std::array<bool, 8> hasColorTarget{};
        u32 colorTargetCount{}; //!< The slots that the draw has (the highest slot that has a render target plus one)
        i32 viewportX{}, viewportY{}, viewportWidth{}, viewportHeight{};
        bool flipY{}; //!< If the image is flipped vertically (the Vulkan viewport has a negative height), done with GL_EXT_clip_control
        float minDepth{0.0f}, maxDepth{1.0f};
        u32 mode{}; //!< A GLenum
        bool indexed{};
        u32 indexType{}; //!< A GLenum
        u32 count{};
        u32 instanceCount{};
        i32 baseVertex{}; //!< Added to every index (negative: the vertex data starts at the lowest index that the draw uses)
        std::vector<u8> vertexData; //!< The vertices that the draw reads of every stream, one after the other
        std::vector<u8> indexData;
        std::array<GlVertexAttribute, DrawVertexAttributeCount> attributes;
        std::array<GlVertexStream, DrawVertexStreamCount> streams;
        std::vector<GlUniformData> uniforms;
        std::vector<GlTextureBinding> textures;
        std::array<GlBlendState, 8> blends;
        std::array<u8, 8> colorMasks{0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF}; //!< Per slot: bit 0 red, 1 green, 2 blue, 3 alpha
        bool cullEnable{};
        u32 cullFace{}; //!< A GLenum
        u32 frontFace{}; //!< A GLenum
        bool scissorEnable{};
        i32 scissorX{}, scissorY{}, scissorWidth{}, scissorHeight{};
        bool primitiveRestart{};
        bool depthBiasEnable{};
        bool depthClampEnable{};
        u8 nativePolygonMode{}; //!< 1 for lines and 2 for points when the driver has GL_NV_polygon_mode (otherwise the indices are made into lines or points), 0 for filled polygons
        u32 patchSize{};
        float depthBiasUnits{}, depthBiasSlope{};
        std::array<float, 4> blendConstants{};
        bool hasDepthTarget{};
        GuestTexture depthTarget{};
        GlDepthStencilState depthStencil;
    };

    /**
     * @return If the vertex attribute of the guest can be given to OpenGL ES (the unsupported ones are the ones that have no OpenGL ES vertex format)
     */
    bool MakeVertexAttribute(const GlPipelineLayout::Attribute &source, GlVertexAttribute &attribute);

    /**
     * @return The bytes of one vertex of an attribute (the end of the last attribute of a vertex says how much of a vertex is read)
     */
    u32 VertexAttributeBytes(const GlPipelineLayout::Attribute &source);

    /**
     * @return The OpenGL ES primitive mode of a topology of the guest (the value of engine::DrawTopology), 0xFFFFFFFF if there isn't one
     */
    u32 ToGlPrimitiveMode(u32 topology);

    /**
     * @brief A storage buffer of a compute dispatch: the copy of its memory made when the dispatch was recorded
     */
    struct GlComputeStorage {
        u32 binding{};
        u64 address{}; //!< Where the data is in the memory of the guest (the address of the buffer rounded down to the alignment that the shader assumes)
        bool written{};
        std::vector<u8> data;
    };

    struct GlComputeCommand {
        u64 pipelineId{};
        u32 gridX{}, gridY{}, gridZ{};
        std::vector<GlUniformData> uniforms;
        std::vector<GlComputeStorage> storage;
        std::vector<GlTextureBinding> textures;
        std::vector<GlImageBinding> images;
    };

    /**
     * @brief What the compute shaders wrote to the memory of the guest. The commands of the OpenGL ES backend run when a frame is presented, so a draw or a dispatch that comes after a dispatch has copied the
     *        memory before the dispatch ran: this is applied over their copies when they run
     * @note The results of the dispatches stay until they are replaced, if the guest CPU writes that memory afterwards the results are still applied (what the compute shaders write is meant to be read by the GPU)
     */
    class GlComputeResults {
      private:
        struct Entry {
            u64 address;
            std::vector<u8> data;
        };
        std::vector<Entry> entries; //!< The oldest first
        size_t totalBytes{};

      public:
        void Store(u64 address, const u8 *data, size_t size);

        /**
         * @return If any result overlaps [address, address + size)
         */
        bool Intersects(u64 address, size_t size) const;

        /**
         * @brief Copies the parts of the results that overlap the range into 'destination' (which holds the range)
         */
        void Overlay(u64 address, u8 *destination, size_t size) const;
    };

    /**
     * @brief The OpenGL ES objects that draws use (a vertex array, the buffers that the data of a draw is streamed through and the uniform buffers)
     * @note Every function **must** be called with the OpenGL ES context current on the calling thread
     */
    class GlDrawResources {
      private:
        u32 vertexArray{}, vertexBuffer{}, indexBuffer{};
        std::array<u32, DrawMaxUniformBindings> uniformBuffers{};
        std::array<std::shared_ptr<const std::vector<u8>>, DrawMaxUniformBindings> uploaded; //!< What each uniform buffer holds (so the same contents aren't uploaded again)
        u32 loggedErrors{};
        u32 loggedViewports{};
        bool capturing{}; //!< If the draws of this frame are written to the log (see BeginFrameCapture)
        u32 captures{}, captureDraws{}, captureTotal{}, captureDepthOnly{};
        i64 nextCaptureMs{};
        u32 loggedTextureFailures{};
        std::map<std::array<u32, 8>, u32> samplers; //!< The sampler objects, by the sampler of the guest
        GlComputeResults computeResults;
        std::array<u32, 32> storageBuffers{}; //!< The buffers that the storage blocks of the compute shaders are bound to, by binding
        std::map<u64, u32> appliedSwizzle; //!< The channel swizzle that is set in each texture (by GlTexture::Id), packed with 8 bits per channel
        i32 lastViewportWidth{-1};
        bool lastFlip{};

      public:
        GlDrawResources();

        ~GlDrawResources();

        GlDrawResources(const GlDrawResources &) = delete;

        GlDrawResources &operator=(const GlDrawResources &) = delete;

        /**
         * @brief Runs a draw: binds the program, the render target, the vertex and index data and the constant buffers, and draws
         * @note The state of the fixed function parts of the pipeline (blend, depth, culling, scissor) is NOT translated yet (phase 5): the draw uses no blending, no depth test, no culling and no scissor
         */
        void Execute(GlRenderContext &context, const GlDrawCommand &command);

        /**
         * @brief Runs a compute dispatch: binds the program, the constant buffers and the storage buffers (the memory of the guest at the time of the recording with the results of the earlier dispatches
         *        applied), dispatches, and reads the storage buffers that the shader writes back (they are kept as results, see GlComputeResults)
         */
        void ExecuteCompute(GlRenderContext &context, const GlComputeCommand &command);

        /**
         * @brief Starts writing to the log every draw of the next frame (state, target, textures and the color of the pixel at the center of the viewport after the draw), a few times per run: it tells what draws do to the image
         * @note Call it right before the commands of a frame run, and EndFrameCapture() after them
         */
        void BeginFrameCapture();

        void EndFrameCapture();

      private:
        u32 GetSampler(const std::array<u32, 8> &control, bool integerTexture);
        void BindUniformBuffers(const std::vector<GlUniformData> &uniforms, GlDrawStats &stats);
        void BindTextures(GlRenderContext &context, const std::vector<GlTextureBinding> &textures, GlDrawStats &stats, std::string *captureText);
    };
}
