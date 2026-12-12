// SPDX-License-Identifier: MPL-2.0

#include <string_view>
#include <atomic>
#include <GLES3/gl32.h>
#include <EGL/egl.h>
#include "gl_caps.h"

namespace skyline::gpu::gl {
    GlCapabilities &GlCapabilities::Get() {
        static GlCapabilities capabilities;
        return capabilities;
    }

    void GlCapabilities::Initialize(const GlInfo &info) {
        auto has{[&](std::string_view name) { return info.HasExtension(name); }};
        norm16 = has("GL_EXT_texture_norm16");
        s3tc = has("GL_EXT_texture_compression_s3tc");
        s3tcSrgb = s3tc && (has("GL_EXT_texture_compression_s3tc_srgb") || has("GL_NV_sRGB_formats"));
        rgtc = has("GL_EXT_texture_compression_rgtc");
        bptc = has("GL_EXT_texture_compression_bptc");
        astc = has("GL_KHR_texture_compression_astc_ldr");
        renderSnorm = has("GL_EXT_render_snorm");
        debug = has("GL_KHR_debug") || info.IsEs32OrNewer();
        depthClamp = has("GL_EXT_depth_clamp");
        clipControl = has("GL_EXT_clip_control");
        baseInstance = has("GL_EXT_base_instance");
        blendFuncExtended = has("GL_EXT_blend_func_extended");
        mirrorClampToEdge = has("GL_EXT_texture_mirror_clamp_to_edge");
        anisotropic = has("GL_EXT_texture_filter_anisotropic");
        polygonMode = has("GL_NV_polygon_mode");
        polygonOffsetClamp = has("GL_EXT_polygon_offset_clamp");
        subgroup = false;
        for (const auto &extension : info.extensions)
            if (extension.starts_with("GL_KHR_shader_subgroup"))
                subgroup = true;
        float16 = has("GL_EXT_shader_explicit_arithmetic_types_float16") || has("GL_AMD_gpu_shader_half_float");
        int64 = has("GL_EXT_shader_explicit_arithmetic_types_int64") || has("GL_ARB_gpu_shader_int64");
        geometryShader = info.IsEs32OrNewer() || has("GL_EXT_geometry_shader");
        tessellationShader = info.IsEs32OrNewer() || has("GL_EXT_tessellation_shader");
        initialized = true;
    }

    void GlCapabilities::LogReport() const {
        static bool logged{};
        if (logged || !initialized)
            return;
        logged = true;

        struct Feature {
            const char *extension;
            bool available;
            const char *whenAvailable;
            const char *whenMissing;
        };

        // Native: the backend uses what the driver has. EMULATED: the driver doesn't have it and the backend does it another way. NOT EMULATED: the driver doesn't have it and the backend can't do without it
        const Feature features[]{
            {"GL_EXT_texture_norm16", norm16, "NATIVE: R16 and RG16 normalized textures", "EMULATED: 16 bit floats, converted when the texture is uploaded (about 11 bits of precision)"},
            {"GL_EXT_texture_compression_s3tc", s3tc, "NATIVE: BC1, BC2 and BC3 are uploaded compressed", "EMULATED: BC1 to BC3 are decoded on the CPU to RGBA8"},
            {"GL_EXT_texture_compression_s3tc_srgb", s3tcSrgb, "NATIVE: the sRGB versions of BC1 to BC3 are uploaded compressed", "EMULATED: decoded on the CPU to sRGB RGBA8"},
            {"GL_EXT_texture_compression_rgtc", rgtc, "NATIVE: BC4 and BC5 are uploaded compressed", "EMULATED: BC4 and BC5 are decoded on the CPU"},
            {"GL_EXT_texture_compression_bptc", bptc, "NATIVE: BC6H and BC7 are uploaded compressed", "EMULATED: BC6H and BC7 are decoded on the CPU"},
            {"GL_KHR_texture_compression_astc_ldr", astc, "NATIVE: ASTC textures are uploaded compressed", "NOT EMULATED: ASTC textures can't be made"},
            {"GL_EXT_render_snorm", renderSnorm, "NATIVE: the signed normalized formats (R8, RG8, RGBA8, R16, RG16) are render targets", "EMULATED: they are 16 bit floats (the values from -1 to 1 are kept), converted when the texture is uploaded"},
            {"GL_EXT_clip_control", clipControl, "NATIVE: the clip space of Vulkan (depth from 0 to 1, Y flipped)", "NOT EMULATED: the images come out upside down and the depth is from -1 to 1"},
            {"GL_EXT_depth_clamp", depthClamp, "NATIVE: depth clamp", "NOT EMULATED: the geometry past the near and far planes is clipped"},
            {"GL_EXT_base_instance", baseInstance, "AVAILABLE, NOT USED: the base instance of OpenGL divides differently, the offset of the instanced streams is used", "EMULATED: the base instance moves the start of the instanced vertex streams"},
            {"GL_EXT_blend_func_extended", blendFuncExtended, "NATIVE: the dual source blend factors", "NOT EMULATED: the dual source blend factors are taken as ONE"},
            {"GL_EXT_texture_mirror_clamp_to_edge", mirrorClampToEdge, "NATIVE: mirror clamp to edge", "EMULATED: clamp to edge"},
            {"GL_EXT_texture_filter_anisotropic", anisotropic, "NATIVE: anisotropic filtering with the value of the sampler of the guest", "NOT EMULATED: the anisotropy of the samplers is ignored"},
            {"GL_NV_polygon_mode", polygonMode, "NATIVE: lines and points instead of filled polygons", "EMULATED: the triangles are drawn as lines or points with indices that the backend makes"},
            {"GL_EXT_polygon_offset_clamp", polygonOffsetClamp, "AVAILABLE, NOT USED YET: the clamp of the depth bias", "NOT EMULATED: the clamp of the depth bias is ignored"},
            {"GL_KHR_shader_subgroup (any)", subgroup, "AVAILABLE, NOT USED: SPIRV-Cross can't write the subgroup operations for OpenGL ES", "NOT EMULATED: the shaders that use subgroup operations (shuffle, ballot, lane id) don't link"},
            {"16 bit floats in shaders", float16, "AVAILABLE, NOT USED: SPIRV-Cross can't write them for OpenGL ES", "EMULATED: the shader compiler uses 32 bit floats"},
            {"64 bit integers in shaders", int64, "AVAILABLE, NOT USED: SPIRV-Cross can't write them for OpenGL ES", "EMULATED: the shader compiler uses 32 bit integers"},
            {"geometry shaders", geometryShader, "NATIVE", "NOT EMULATED: the pipelines with geometry shaders don't link"},
            {"tessellation shaders", tessellationShader, "NATIVE", "NOT EMULATED: the pipelines with tessellation shaders don't link"},
        };

        for (const auto &feature : features)
            LOGINF("OpenGL ES feature {}: {} -> {}", feature.extension, feature.available ? "AVAILABLE" : "MISSING", feature.available ? feature.whenAvailable : feature.whenMissing);

        // The functions that the backend gets with eglGetProcAddress (libGLESv2 doesn't export them): the ones that come back null are written here, calling one would end the emulator
        struct Procedure {
            const char *name;
            const char *use;
        };
        const Procedure procedures[]{
            {"glClipControlEXT", "the clip space of Vulkan (GL_EXT_clip_control)"},
            {"glPolygonModeNV", "polygon mode with GL_NV_polygon_mode"},
        };
        for (const auto &procedure : procedures)
            LOGINF("OpenGL ES procedure {}: {} ({})", procedure.name, eglGetProcAddress(procedure.name) ? "available" : "NOT AVAILABLE (null)", procedure.use);
    }

    namespace {
        void GL_APIENTRY DebugMessage(GLenum, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *) {
            static std::atomic<u32> logged{};
            u32 count{logged++};
            if (count >= 150 && count % 1000 != 0)
                return; // A driver can write the same warning for every draw

            const char *typeText;
            switch (type) {
                case 0x824C:
                    typeText = "error";
                    break;
                case 0x824D:
                    typeText = "deprecated behavior";
                    break;
                case 0x824E:
                    typeText = "undefined behavior";
                    break;
                case 0x824F:
                    typeText = "portability";
                    break;
                case 0x8250:
                    typeText = "performance";
                    break;
                default:
                    typeText = "other";
                    break;
            }
            LOGINF("OpenGL ES driver message ({}, severity 0x{:X}, id {}, #{}): {}", typeText, severity, id, count + 1, std::string_view{message, static_cast<size_t>(length)});
        }
    }

    void GlCapabilities::LogLimits() const {
        struct Limit {
            const char *name;
            GLenum parameter;
            i64 needed; //!< What the backend assumes (0 if it doesn't assume anything)
            const char *why;
        };
        const Limit limits[]{
            {"GL_MAX_TEXTURE_SIZE", GL_MAX_TEXTURE_SIZE, 8192, "the biggest textures and render targets of the guest"},
            {"GL_MAX_3D_TEXTURE_SIZE", GL_MAX_3D_TEXTURE_SIZE, 0, ""},
            {"GL_MAX_ARRAY_TEXTURE_LAYERS", GL_MAX_ARRAY_TEXTURE_LAYERS, 256, "texture arrays"},
            {"GL_MAX_TEXTURE_IMAGE_UNITS", GL_MAX_TEXTURE_IMAGE_UNITS, 16, "the samplers of a fragment shader"},
            {"GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS", GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, 64, "the samplers of all the stages of a pipeline (the units are numbered by the order of the Vulkan descriptors, up to 64)"},
            {"GL_MAX_UNIFORM_BUFFER_BINDINGS", GL_MAX_UNIFORM_BUFFER_BINDINGS, 84, "the constant buffers of all the stages (the backend binds up to 84)"},
            {"GL_MAX_UNIFORM_BLOCK_SIZE", GL_MAX_UNIFORM_BLOCK_SIZE, 65536, "a constant buffer is a block of 64 KB"},
            {"GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS", GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, 16, "the storage buffers of the compute shaders (the shaders of the games use up to 9)"},
            {"GL_MAX_SHADER_STORAGE_BLOCK_SIZE", GL_MAX_SHADER_STORAGE_BLOCK_SIZE, 32 * 1024 * 1024, "a storage buffer of a compute shader (up to 32 MB are copied)"},
            {"GL_MAX_IMAGE_UNITS", GL_MAX_IMAGE_UNITS, 8, "the storage images of the compute shaders"},
            {"GL_MAX_VERTEX_ATTRIBS", GL_MAX_VERTEX_ATTRIBS, 32, "the 32 vertex attributes of the Maxwell GPU"},
            {"GL_MAX_VERTEX_ATTRIB_BINDINGS", GL_MAX_VERTEX_ATTRIB_BINDINGS, 16, "the 16 vertex streams"},
            {"GL_MAX_VERTEX_ATTRIB_STRIDE", GL_MAX_VERTEX_ATTRIB_STRIDE, 4095, "the stride of a vertex stream (12 bits in the guest)"},
            {"GL_MAX_VERTEX_ATTRIB_RELATIVE_OFFSET", GL_MAX_VERTEX_ATTRIB_RELATIVE_OFFSET, 16383, "the offset of an attribute in its vertex (14 bits in the guest)"},
            {"GL_MAX_DRAW_BUFFERS", GL_MAX_DRAW_BUFFERS, 8, "the 8 color render targets"},
            {"GL_MAX_COLOR_ATTACHMENTS", GL_MAX_COLOR_ATTACHMENTS, 8, "the 8 color render targets"},
            {"GL_MAX_COMPUTE_SHARED_MEMORY_SIZE", GL_MAX_COMPUTE_SHARED_MEMORY_SIZE, 16384, "the shared memory of the compute shaders"},
            {"GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS", GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, 128, "the threads of a workgroup"},
        };

        for (const auto &limit : limits) {
            GLint value{};
            glGetIntegerv(limit.parameter, &value);
            if (limit.needed && value < limit.needed)
                LOGINF("OpenGL ES limit {} = {}: LOWER than the {} that the backend assumes for {}", limit.name, value, limit.needed, limit.why);
            else
                LOGINF("OpenGL ES limit {} = {}{}{}", limit.name, value, limit.needed ? " (enough for " : "", limit.needed ? std::string{limit.why} + ")" : std::string{});
        }
        while (glGetError() != GL_NO_ERROR) {}
    }

    void GlCapabilities::EnableDebugOutput() const {
        if (!debug)
            return;

        glEnable(0x92E0); // GL_DEBUG_OUTPUT
        glDebugMessageCallback(DebugMessage, nullptr);
        glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, 0x826B, 0, nullptr, GL_FALSE); // Not the notifications
    }
}
