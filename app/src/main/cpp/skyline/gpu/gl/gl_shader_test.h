// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <condition_variable>
#include <memory>
#include <thread>
#include <EGL/egl.h>
#include <vulkan/vulkan.hpp>
#include <common.h>
#include "spirv_to_glsl.h"

namespace skyline::gpu::gl {
    /**
     * @brief A storage buffer of a compute shader: where the guest keeps its address and size, and where it is bound
     */
    struct GlComputeStorageBuffer {
        u32 binding; //!< The binding of the storage block in the program
        u32 cbufIndex; //!< The constant buffer of the dispatch that holds the descriptor of the buffer (the address of 64 bits and the size of 32 bits)
        u32 cbufOffset;
        bool written;
    };

    /**
     * @brief What the OpenGL ES backend needs to dispatch a compute shader
     */
    struct GlComputeInfo {
        std::vector<GlComputeStorageBuffer> storageBuffers;
        u32 alignment{16}; //!< The alignment the shader assumes for the address that a storage buffer is bound at (it adds what the address has over it to its offsets)
        bool unsupportedResources{}; //!< If the shader uses textures, images, texel buffers or arrays of buffers, which the dispatch doesn't bind yet
    };

    /**
     * @brief Writes the SPIR-V of a shader that SPIRV-Cross couldn't convert to the log (base64, a few shaders per run) so what it doesn't handle can be found
     * @param spirv The words of the module, empty if the module itself couldn't be made
     */
    void LogFailedSpirv(u64 shaderHash, const std::vector<u32> &spirv, const std::string &error);

    /**
     * @brief A uniform block of a linked program and the guest constant buffer that it reads (item E12, phase 4D)
     */
    struct GlPipelineUniformBuffer {
        u32 stage; //!< The shader stage of the guest (the value of engine::ShaderStage: 0 vertex, 1 tessellation control, 2 tessellation evaluation, 3 geometry, 4 fragment)
        u32 constantBuffer; //!< The index of the constant buffer in that stage
        u32 binding; //!< The binding of the uniform block in the program
    };

    /**
     * @brief The GLSL ES that is made from the shaders of a pipeline (SPIRV-Cross over the SPIR-V that the shader compiler makes for Vulkan) is compiled and linked with the OpenGL ES driver, and the results go to
     *        the log with the errors of the driver grouped so the most common ones show first (item E12, phase 4)
     * @note A pipeline is a unit: the stages are linked together, so the interface between them (the locations of what a stage writes and the next one reads) is checked too
     */
    class GlShaderTest {
      public:
        /**
         * @brief The GLSL of one stage of a pipeline
         */
        struct StageSource {
            vk::ShaderStageFlagBits stage;
            u64 hash; //!< The hash of the guest shader
            std::string source;
            std::string emitError; //!< If the GLSL couldn't be made, what went wrong (the source is empty)
            u32 guestStage{}; //!< The shader stage of the guest that the stage is for (the value of engine::ShaderStage), used to bind the constant buffers
            std::vector<GlUniformBufferBinding> uniformBuffers; //!< The uniform blocks of the stage and the guest constant buffer of each
        };

      private:
        struct Pending {
            u64 pipelineId;
            std::vector<StageSource> stages;
        };

        static constexpr size_t MaxPending{32};
        static constexpr size_t MaxLoggedFailures{12}; //!< The first failures are logged in full (error and the line of the source that has it)

        std::atomic<bool> enabled{};
        mutable std::mutex mutex;
        std::condition_variable pendingChanged; //!< Wakes the threads that link the pipelines when there is one to link
        std::deque<Pending> pending;

        std::vector<std::thread> workers; //!< The threads that link the pipelines (each one has a context that shares the objects of the context of the presentation)
        std::atomic<bool> stopWorkers{};
        std::atomic<u32> activeWorkers{}; //!< How many of the threads made their context and are linking
        std::mutex statsMutex; //!< The failure counters and the objects that are made once and used by every thread
        std::atomic<u64> compiledShaders{}, failedShaders{}, linkedPrograms{}, failedPrograms{}, cachedPrograms{}, savedPrograms{};
        std::string cacheDirectory; //!< Where the linked programs are kept between runs (the program binaries of the driver), empty for no cache, 'mutex' has to be locked
        std::atomic<u32> loggedFailures{};
        std::map<std::string, u64> errorCounts; //!< The first line of the error of the driver (without the position) -> how many shaders or programs had it
        std::unordered_map<u64, u32> programs; //!< The linked programs by the id of the pipeline
        std::unordered_map<u64, std::shared_ptr<const GlComputeInfo>> computeInfos; //!< 'mutex' has to be locked
        std::unordered_map<u64, std::shared_ptr<const std::vector<GlPipelineUniformBuffer>>> uniformBufferMaps; //!< The uniform blocks of every pipeline that was submitted, 'mutex' has to be locked
        i64 lastSummaryMs{};
        u32 emptyFragmentShader{}; //!< A fragment shader that does nothing, for the pipelines that have none (OpenGL ES can't link a program without one that isn't separable)

        /**
         * @return The shader object, 0 if it didn't compile (the failure is counted and logged)
         */
        u32 Compile(u64 pipelineId, const StageSource &stage);

        void Link(const Pending &pipeline);

        void CountError(const std::string &log);

        void LogSummary();

      public:
        static GlShaderTest &Get();

        void Enable();

        /**
         * @brief Starts threads that compile and link the pipelines: the driver of the test device takes a few tenths of a second for each and a game asks for hundreds, the draws of a pipeline are skipped until it's linked
         * @param display, config, shareContext The context of the presentation thread, the contexts of the threads share its objects
         */
        void StartWorkers(EGLDisplay display, EGLConfig config, EGLContext shareContext, u32 count);

        /**
         * @brief Stops the threads (the context that they share has to be destroyed after this)
         */
        void StopWorkers();

        /**
         * @brief Sets the directory where the linked programs are kept between runs: a game asks for hundreds of pipelines, the driver of the test device takes seconds for each and the binaries load in milliseconds
         * @note A binary only loads on the driver that made it, one that doesn't load is made again
         */
        void SetCacheDirectory(std::string directory);

        bool IsEnabled() const {
            return enabled.load(std::memory_order_relaxed);
        }

        /**
         * @brief Queues the stages of a pipeline to be compiled and linked
         * @note Can be called from any thread
         */
        void SubmitPipeline(u64 pipelineId, std::vector<StageSource> stages);

        /**
         * @brief Compiles and links a few of the queued pipelines and writes the summary to the log once in a while
         * @note The OpenGL ES context **must** be current on the calling thread
         */
        void Process();

        /**
         * @return Which guest constant buffer each uniform block of a pipeline reads, nullptr if the pipeline wasn't submitted
         * @note Can be called from any thread (the map is known as soon as the pipeline is submitted, before it's linked)
         */
        std::shared_ptr<const std::vector<GlPipelineUniformBuffer>> GetUniformBuffers(u64 pipelineId);

        /**
         * @brief Sets what a compute pipeline needs to be dispatched (see GlComputeInfo)
         */
        void SetComputeInfo(u64 pipelineId, GlComputeInfo info);

        /**
         * @return What a compute pipeline needs to be dispatched, nullptr if it wasn't set
         * @note Can be called from any thread
         */
        std::shared_ptr<const GlComputeInfo> GetComputeInfo(u64 pipelineId);

        /**
         * @return The linked program of a pipeline, 0 if there isn't one (it wasn't processed yet or it failed)
         * @note The OpenGL ES context **must** be current on the calling thread
         */
        u32 GetProgram(u64 pipelineId) const;

        /**
         * @brief Changes the GLSL for desktop OpenGL 4.6 to something OpenGL ES 3.2 can take: the version, the precision of every type and the desktop only extensions (the GLSL of SPIRV-Cross needs nothing)
         */
        static std::string AdaptToEs(const std::string &source);
    };
}
