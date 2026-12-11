// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <string>
#include <mutex>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <GLES3/gl32.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <pthread.h>
#include <fmt/format.h>
#include "gl_caps.h"
#include "gl_shader_test.h"
#include "gl_draw.h"

namespace skyline::gpu::gl {
    void LogFailedSpirv(u64 shaderHash, const std::vector<u32> &spirv, const std::string &error) {
        static std::mutex logMutex;
        static std::vector<u64> logged;
        std::scoped_lock lock{logMutex};
        if (spirv.empty() || logged.size() >= 4 || std::ranges::find(logged, shaderHash) != logged.end())
            return;
        logged.push_back(shaderHash);

        constexpr char Alphabet[]{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
        const auto *bytes{reinterpret_cast<const u8 *>(spirv.data())};
        size_t size{spirv.size() * sizeof(u32)};
        std::string encoded;
        for (size_t i{}; i < size; i += 3) {
            u32 chunk{static_cast<u32>(bytes[i]) << 16 | (i + 1 < size ? static_cast<u32>(bytes[i + 1]) << 8 : 0) | (i + 2 < size ? bytes[i + 2] : 0)};
            encoded.push_back(Alphabet[chunk >> 18 & 63]);
            encoded.push_back(Alphabet[chunk >> 12 & 63]);
            encoded.push_back(i + 1 < size ? Alphabet[chunk >> 6 & 63] : '=');
            encoded.push_back(i + 2 < size ? Alphabet[chunk & 63] : '=');
        }

        constexpr size_t LineSize{240};
        size_t lines{(encoded.size() + LineSize - 1) / LineSize};
        LOGINF("OpenGL ES SPIR-V of the shader {:016X} that couldn't be converted ({}): {} bytes, {} line(s) of base64 follow", shaderHash, error, size, lines);
        for (size_t i{}; i < lines; i++)
            LOGINF("GLSPV {:016X} {}/{} {}", shaderHash, i + 1, lines, encoded.substr(i * LineSize, LineSize));
    }

    GlShaderTest &GlShaderTest::Get() {
        static GlShaderTest test;
        return test;
    }

    void GlShaderTest::SetCacheDirectory(std::string directory) {
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        std::scoped_lock lock{mutex};
        cacheDirectory = error ? std::string{} : std::move(directory);
    }

    void GlShaderTest::Enable() {
        enabled.store(true, std::memory_order_relaxed);
    }

    void GlShaderTest::SubmitPipeline(u64 pipelineId, std::vector<StageSource> stages) {
        auto uniformBuffers{std::make_shared<std::vector<GlPipelineUniformBuffer>>()};
        for (const auto &stage : stages)
            for (const auto &uniformBuffer : stage.uniformBuffers)
                uniformBuffers->push_back({stage.guestStage, uniformBuffer.constantBuffer, uniformBuffer.binding});

        std::scoped_lock lock{mutex};
        uniformBufferMaps[pipelineId] = std::move(uniformBuffers);
        if (pending.size() >= MaxPending)
            pending.pop_front(); // The newest pipelines are the ones that matter, the thread that compiles can't keep up with a game that creates many
        pending.push_back({pipelineId, std::move(stages)});
        pendingChanged.notify_one();
    }

    std::shared_ptr<const std::vector<GlPipelineUniformBuffer>> GlShaderTest::GetUniformBuffers(u64 pipelineId) {
        std::scoped_lock lock{mutex};
        auto it{uniformBufferMaps.find(pipelineId)};
        return it != uniformBufferMaps.end() ? it->second : nullptr;
    }

    void GlShaderTest::SetComputeInfo(u64 pipelineId, GlComputeInfo info) {
        std::scoped_lock lock{mutex};
        computeInfos[pipelineId] = std::make_shared<const GlComputeInfo>(std::move(info));
    }

    std::shared_ptr<const GlComputeInfo> GlShaderTest::GetComputeInfo(u64 pipelineId) {
        std::scoped_lock lock{mutex};
        auto it{computeInfos.find(pipelineId)};
        return it != computeInfos.end() ? it->second : nullptr;
    }

    u32 GlShaderTest::GetProgram(u64 pipelineId) const {
        std::scoped_lock lock{mutex};
        auto it{programs.find(pipelineId)};
        return it != programs.end() ? it->second : 0;
    }

    std::string GlShaderTest::AdaptToEs(const std::string &source) {
        if (source.starts_with("#version 320 es"))
            return source; // SPIRV-Cross already makes GLSL ES 3.20 with its own precisions

        // Every sampler and image type needs a precision in OpenGL ES (the ones that have a default are only the first few), declared once at the top
        constexpr const char *Header{
            "#version 320 es\n"
            "precision highp float;\n"
            "precision highp int;\n"
            "precision highp sampler2D;\nprecision highp sampler3D;\nprecision highp samplerCube;\nprecision highp sampler2DArray;\n"
            "precision highp sampler2DShadow;\nprecision highp samplerCubeShadow;\nprecision highp sampler2DArrayShadow;\n"
            "precision highp isampler2D;\nprecision highp isampler3D;\nprecision highp isamplerCube;\nprecision highp isampler2DArray;\n"
            "precision highp usampler2D;\nprecision highp usampler3D;\nprecision highp usamplerCube;\nprecision highp usampler2DArray;\n"
            "precision highp samplerBuffer;\nprecision highp isamplerBuffer;\nprecision highp usamplerBuffer;\n"
            "precision highp image2D;\nprecision highp image3D;\nprecision highp imageCube;\nprecision highp image2DArray;\n"
            "precision highp iimage2D;\nprecision highp iimage3D;\nprecision highp iimage2DArray;\n"
            "precision highp uimage2D;\nprecision highp uimage3D;\nprecision highp uimage2DArray;\nprecision highp uimageBuffer;\n"
        };

        std::string adapted{Header};
        size_t position{};
        bool first{true};
        while (position < source.size()) {
            size_t end{source.find('\n', position)};
            end = end == std::string::npos ? source.size() : end + 1;
            std::string_view line{std::string_view{source}.substr(position, end - position)};
            position = end;

            if (first) {
                first = false;
                if (line.starts_with("#version"))
                    continue; // Replaced by the header
            }

            // The extensions of desktop OpenGL aren't known to OpenGL ES (using what they give is an error later, this only keeps the warnings out of the log)
            if (line.starts_with("#extension GL_ARB_") || line.starts_with("#extension GL_NV_") || line.starts_with("#extension GL_AMD_"))
                continue;

            adapted += line;
        }
        return adapted;
    }

    void GlShaderTest::CountError(const std::string &log) {
        // The key of the summary is the first error without the position ("0:123(45): error: ..." -> "error: ...")
        size_t firstError{log.find("rror")};
        std::string key{firstError == std::string::npos ? log.substr(0, 120) : log.substr(firstError, std::min<size_t>(log.find('\n', firstError) - firstError, 160))};
        std::scoped_lock lock{statsMutex};
        errorCounts[key]++;
    }

    u32 GlShaderTest::Compile(u64 pipelineId, const StageSource &stage) {
        if (!stage.emitError.empty()) {
            failedShaders++;
            {
                std::scoped_lock lock{statsMutex};
                errorCounts["GLSL conversion: " + stage.emitError.substr(0, 150)]++;
            }
            if (loggedFailures < MaxLoggedFailures) {
                loggedFailures++;
                LOGINF("OpenGL ES pipeline {}: the GLSL of the shader {:016X} ({}) couldn't be made: {}", pipelineId, stage.hash, vk::to_string(stage.stage), stage.emitError.substr(0, 400));
            }
            return 0;
        }

        GLenum type;
        switch (stage.stage) {
            case vk::ShaderStageFlagBits::eVertex:
                type = GL_VERTEX_SHADER;
                break;
            case vk::ShaderStageFlagBits::eTessellationControl:
                type = GL_TESS_CONTROL_SHADER;
                break;
            case vk::ShaderStageFlagBits::eTessellationEvaluation:
                type = GL_TESS_EVALUATION_SHADER;
                break;
            case vk::ShaderStageFlagBits::eGeometry:
                type = GL_GEOMETRY_SHADER;
                break;
            case vk::ShaderStageFlagBits::eFragment:
                type = GL_FRAGMENT_SHADER;
                break;
            case vk::ShaderStageFlagBits::eCompute:
                type = GL_COMPUTE_SHADER;
                break;
            default:
                return 0;
        }

        std::string adapted{AdaptToEs(stage.source)};
        const char *text{adapted.c_str()};
        GLuint name{glCreateShader(type)};
        glShaderSource(name, 1, &text, nullptr);
        glCompileShader(name);

        GLint status{};
        glGetShaderiv(name, GL_COMPILE_STATUS, &status);
        if (status) {
            compiledShaders++;
            return name;
        }

        failedShaders++;
        GLint length{};
        glGetShaderiv(name, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<size_t>(std::max(length, 1)), '\0');
        glGetShaderInfoLog(name, length, nullptr, log.data());
        CountError(log);

        if (loggedFailures < MaxLoggedFailures) {
            loggedFailures++;

            // The line of the source that has the first error: the log has "0:<line>"
            std::string line;
            size_t colon{log.find("0:")};
            if (colon != std::string::npos) {
                size_t lineNumber{static_cast<size_t>(std::strtoul(log.c_str() + colon + 2, nullptr, 10))};
                size_t start{};
                for (size_t i{1}; i < lineNumber && start != std::string::npos; i++) {
                    start = adapted.find('\n', start);
                    if (start != std::string::npos)
                        start++;
                }
                if (start != std::string::npos)
                    line = adapted.substr(start, std::min<size_t>(adapted.find('\n', start) - start, 240));
            }

            LOGINF("OpenGL ES pipeline {}: shader {:016X} ({}) failed to compile: {} | line: {}", pipelineId, stage.hash, vk::to_string(stage.stage), log.substr(0, 400), line);
        }
        glDeleteShader(name);
        return 0;
    }

    namespace {
        // The file of a program in the cache: the sources of its stages, the driver and the GPU decide the name
        std::string CacheFileName(const std::string &directory, const std::vector<GlShaderTest::StageSource> &stages) {
            u64 hash{0xCBF29CE484222325ULL};
            auto add{[&hash](const void *data, size_t size) {
                for (size_t i{}; i < size; i++) {
                    hash ^= static_cast<const u8 *>(data)[i];
                    hash *= 0x100000001B3ULL;
                }
            }};
            for (const auto &stage : stages) {
                u32 type{static_cast<u32>(stage.stage)};
                add(&type, sizeof(type));
                add(stage.source.data(), stage.source.size());
            }
            for (auto name : {GL_RENDERER, GL_VERSION}) {
                const auto *text{reinterpret_cast<const char *>(glGetString(name))};
                if (text)
                    add(text, std::strlen(text));
            }
            return fmt::format("{}/{:016x}.glprogram", directory, hash);
        }
    }

    void GlShaderTest::Link(const Pending &pipeline) {
        std::string cacheFile;
        {
            std::scoped_lock lock{mutex};
            bool cacheable{!cacheDirectory.empty() && std::ranges::none_of(pipeline.stages, [](const auto &stage) { return stage.source.empty(); })};
            if (cacheable)
                cacheFile = CacheFileName(cacheDirectory, pipeline.stages);
        }

        // A program that was linked in an earlier run loads from the binary that the driver gave
        if (!cacheFile.empty()) {
            if (std::ifstream file{cacheFile, std::ios::binary}) {
                u32 header[2]{};
                file.read(reinterpret_cast<char *>(header), sizeof(header));
                std::vector<char> binary((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                if (file.eof() || file.good()) {
                    TraceShader(pipeline.pipelineId, "loading the program from the cache");
                    GLuint cached{glCreateProgram()};
                    glProgramBinary(cached, header[0], binary.data(), static_cast<GLsizei>(binary.size()));
                    GLint cachedStatus{};
                    glGetProgramiv(cached, GL_LINK_STATUS, &cachedStatus);
                    if (cachedStatus && header[1] == binary.size()) {
                        linkedPrograms++;
                        cachedPrograms++;
                        {
                            std::scoped_lock lock{mutex};
                            programs[pipeline.pipelineId] = cached;
                        }
                        return;
                    }
                    glDeleteProgram(cached);
                }
            }
        }

        TraceShader(pipeline.pipelineId, "compiling the shaders");
        std::vector<GLuint> shaders;
        bool allCompiled{true};
        for (const auto &stage : pipeline.stages) {
            if (auto shader{Compile(pipeline.pipelineId, stage)})
                shaders.push_back(shader);
            else
                allCompiled = false;
        }

        if (!allCompiled || shaders.empty()) {
            failedPrograms++;
            for (auto shader : shaders)
                glDeleteShader(shader);
            return;
        }

        // A pipeline without a fragment shader (a pass that only writes depth, for example) is linked with one that does nothing: OpenGL ES doesn't link a program that only has a vertex shader unless it's separable
        bool hasFragment{std::ranges::any_of(pipeline.stages, [](const auto &stage) { return stage.stage == vk::ShaderStageFlagBits::eFragment || stage.stage == vk::ShaderStageFlagBits::eCompute; })}; // A compute shader is linked alone
        if (!hasFragment) {
            std::unique_lock emptyLock{statsMutex};
            if (!emptyFragmentShader) {
                constexpr const char *EmptyFragment{"#version 320 es\nprecision highp float;\nvoid main() {}\n"};
                emptyFragmentShader = glCreateShader(GL_FRAGMENT_SHADER);
                glShaderSource(emptyFragmentShader, 1, &EmptyFragment, nullptr);
                glCompileShader(emptyFragmentShader);
                glFinish(); // The other threads use it through their contexts
            }
        }

        TraceShader(pipeline.pipelineId, "linking the program");
        GLuint program{glCreateProgram()};
        for (auto shader : shaders)
            glAttachShader(program, shader);
        if (!hasFragment)
            glAttachShader(program, emptyFragmentShader);
        if (!cacheFile.empty())
            glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(program);
        for (auto shader : shaders) {
            glDetachShader(program, shader);
            glDeleteShader(shader);
        }
        if (!hasFragment)
            glDetachShader(program, emptyFragmentShader);

        GLint status{};
        glGetProgramiv(program, GL_LINK_STATUS, &status);
        TraceShader(pipeline.pipelineId, "linked (or failed to link)");
        if (status) {
            linkedPrograms++;
            {
                std::scoped_lock lock{mutex};
                programs[pipeline.pipelineId] = program;
            }

            // Kept for the next run
            if (!cacheFile.empty()) {
                GLint length{};
                glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
                if (length > 0) {
                    std::vector<char> binary(static_cast<size_t>(length));
                    GLsizei written{};
                    GLenum format{};
                    glGetProgramBinary(program, length, &written, &format, binary.data());
                    if (written > 0) {
                        u32 header[2]{static_cast<u32>(format), static_cast<u32>(written)};
                        if (std::ofstream file{cacheFile, std::ios::binary | std::ios::trunc}) {
                            file.write(reinterpret_cast<const char *>(header), sizeof(header));
                            file.write(binary.data(), written);
                            savedPrograms++;
                        }
                    }
                }
            }
            return;
        }

        failedPrograms++;
        GLint length{};
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<size_t>(std::max(length, 1)), '\0');
        glGetProgramInfoLog(program, length, nullptr, log.data());
        CountError("link: " + log);
        if (loggedFailures < MaxLoggedFailures) {
            loggedFailures++;
            std::string stages;
            for (const auto &stage : pipeline.stages)
                stages += fmt::format("{}{}", stages.empty() ? "" : ", ", vk::to_string(stage.stage));
            LOGINF("OpenGL ES pipeline {} ({}) failed to link: {}", pipeline.pipelineId, stages, log.substr(0, 400));
        }
        glDeleteProgram(program);
    }

    void GlShaderTest::LogSummary() {
        auto nowMs{std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
        if (nowMs - lastSummaryMs < 10000)
            return;
        lastSummaryMs = nowMs;

        if (compiledShaders + failedShaders + linkedPrograms + failedPrograms == 0)
            return;

        LOGINF("OpenGL ES shaders so far: {} compiled, {} failed; pipelines: {} linked ({} loaded from the disk cache, {} saved to it), {} failed", compiledShaders.load(), failedShaders.load(), linkedPrograms.load(), cachedPrograms.load(), savedPrograms.load(), failedPrograms.load());

        // The most common errors first
        std::vector<std::pair<std::string, u64>> sorted;
        {
            std::scoped_lock lock{statsMutex};
            sorted.assign(errorCounts.begin(), errorCounts.end());
        }
        std::ranges::sort(sorted, [](const auto &a, const auto &b) { return a.second > b.second; });
        for (size_t i{}; i < std::min<size_t>(sorted.size(), 8); i++)
            LOGINF("OpenGL ES shader error x{}: {}", sorted[i].second, sorted[i].first);
    }

    void GlShaderTest::StartWorkers(EGLDisplay display, EGLConfig config, EGLContext shareContext, u32 count) {
        StopWorkers();
        stopWorkers = false;
        for (u32 i{}; i < count; i++) {
            workers.emplace_back([this, display, config, shareContext, i] {
                pthread_setname_np(pthread_self(), "Sky-GlLink");
                const EGLint attributes[]{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 2, EGL_NONE};
                EGLContext context{eglCreateContext(display, config, shareContext, attributes)};
                if (context == EGL_NO_CONTEXT) {
                    LOGINF("OpenGL ES: the thread {} that links pipelines couldn't make its context (EGL error 0x{:X}), the presentation thread links them", i, eglGetError());
                    return;
                }

                // Without a surface if the driver allows it (EGL_KHR_surfaceless_context), otherwise with a pbuffer of one pixel
                EGLSurface surface{EGL_NO_SURFACE};
                if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
                    const EGLint pbufferAttributes[]{EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
                    surface = eglCreatePbufferSurface(display, config, pbufferAttributes);
                    if (surface == EGL_NO_SURFACE || !eglMakeCurrent(display, surface, surface, context)) {
                        LOGINF("OpenGL ES: the thread {} that links pipelines couldn't use its context (EGL error 0x{:X}), the presentation thread links them", i, eglGetError());
                        if (surface != EGL_NO_SURFACE)
                            eglDestroySurface(display, surface);
                        eglDestroyContext(display, context);
                        return;
                    }
                }

                GlCapabilities::Get().EnableDebugOutput();
                activeWorkers++;
                while (!stopWorkers) {
                    Pending pipeline;
                    {
                        std::unique_lock lock{mutex};
                        pendingChanged.wait_for(lock, std::chrono::milliseconds(200), [this] { return stopWorkers.load() || !pending.empty(); });
                        if (stopWorkers)
                            break;
                        if (pending.empty())
                            continue;
                        pipeline = std::move(pending.front());
                        pending.pop_front();
                    }

                    try {
                        Link(pipeline);
                    } catch (const std::exception &e) {
                        LOGINF("OpenGL ES: linking the pipeline {} failed: {}", pipeline.pipelineId, e.what());
                    }
                    glFlush(); // So the program is there for the other contexts
                }
                activeWorkers--;

                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (surface != EGL_NO_SURFACE)
                    eglDestroySurface(display, surface);
                eglDestroyContext(display, context);
            });
        }
    }

    void GlShaderTest::StopWorkers() {
        stopWorkers = true;
        pendingChanged.notify_all();
        for (auto &worker : workers)
            if (worker.joinable())
                worker.join();
        workers.clear();
        activeWorkers = 0;
    }

    void GlShaderTest::Process() {
        // The threads that link pipelines do it, the presentation thread only writes the summary
        if (activeWorkers > 0) {
            LogSummary();
            return;
        }

        // The pipelines are linked until a time budget is used (the games ask for many at once and a frame can't wait too long): at least one per call, and more when there are many waiting
        auto start{std::chrono::steady_clock::now()};
        size_t pendingCount;
        {
            std::scoped_lock lock{mutex};
            pendingCount = pending.size();
        }
        auto budget{std::chrono::milliseconds{pendingCount > 20 ? 60 : 12}};

        for (size_t i{}; i < 64; i++) {
            Pending pipeline;
            {
                std::scoped_lock lock{mutex};
                if (pending.empty())
                    break;
                pipeline = std::move(pending.front());
                pending.pop_front();
            }
            Link(pipeline);

            if (std::chrono::steady_clock::now() - start > budget)
                break;
        }

        LogSummary();
    }
}
