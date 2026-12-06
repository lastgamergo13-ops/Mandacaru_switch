// SPDX-License-Identifier: MPL-2.0

#include <string_view>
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
    }
}
