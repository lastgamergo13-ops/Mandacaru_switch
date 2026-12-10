// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <common.h>
#include "egl_context.h"

namespace skyline::gpu::gl {
    /**
     * @brief What the OpenGL ES driver of the device has that the Maxwell GPU needs. The backend uses the extensions the driver has and emulates only what it doesn't have
     * @note Filled when the context is made (see EglContext::LogInfo), before any of the backend runs, and not changed after that
     */
    struct GlCapabilities {
        bool norm16{}; //!< GL_EXT_texture_norm16: R16, RG16 and their signed versions as textures and render targets
        bool s3tc{}, s3tcSrgb{}, rgtc{}, bptc{}; //!< BC1 to BC3, their sRGB versions, BC4 and BC5, BC6H and BC7 as compressed textures
        bool astc{}; //!< ASTC LDR textures
        bool debug{}; //!< GL_KHR_debug: the driver writes its warnings and errors to a callback
        bool renderSnorm{}; //!< GL_EXT_render_snorm: the signed normalized formats can be render targets
        bool depthClamp{}; //!< GL_EXT_depth_clamp
        bool clipControl{}; //!< GL_EXT_clip_control: the clip space of Vulkan (the depth from 0 to 1 and the Y axis flipped)
        bool baseInstance{}; //!< GL_EXT_base_instance
        bool blendFuncExtended{}; //!< GL_EXT_blend_func_extended: dual source blending
        bool mirrorClampToEdge{}; //!< GL_EXT_texture_mirror_clamp_to_edge
        bool anisotropic{}; //!< GL_EXT_texture_filter_anisotropic
        bool polygonMode{}; //!< GL_NV_polygon_mode: lines and points instead of filled polygons
        bool polygonOffsetClamp{}; //!< GL_EXT_polygon_offset_clamp
        bool subgroup{}; //!< Any of GL_KHR_shader_subgroup*
        bool float16{}, int64{}; //!< 16 bit floats and 64 bit integers in shaders
        bool geometryShader{}, tessellationShader{};
        bool initialized{};

        static GlCapabilities &Get();

        /**
         * @brief Reads what the driver has from its extension list
         */
        void Initialize(const GlInfo &info);

        /**
         * @brief Writes to the log, for every feature the backend can use, whether the driver has it and what the backend does about it: uses it, emulates it or can't do it (written once per run)
         */
        void LogReport() const;

        /**
         * @brief Makes the driver write its errors, warnings and performance messages to the log, for the context that is current on the calling thread (the contexts of the other threads are separate)
         */
        void EnableDebugOutput() const;

        /**
         * @brief Writes to the log the limits of the driver and, for each one, whether it's enough for what the backend assumes (the context has to be current on the calling thread)
         */
        void LogLimits() const;
    };
}
