// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <memory>
#include <array>
#include <vector>
#include "gl_texture.h"

namespace skyline::gpu::gl {
    /**
     * @brief The OpenGL ES textures of the render targets of the guest, and the framebuffers that render to them: the guest's GPU writes to these textures so their contents live in the OpenGL ES texture
     *        (they are not uploaded from the guest memory like the ones of GlTextureCache)
     * @note The contents aren't copied back to the guest memory yet: a guest CPU read of a render target isn't supported in the OpenGL ES backend
     * @note Every function **must** be called with the OpenGL ES context current on the calling thread
     */
    class GlRenderTargetCache {
      private:
        static constexpr size_t MaxEntries{128}; //!< The render targets that were used the longest ago are destroyed past this (resolution changes leave unused ones behind)

        struct Entry {
            GuestTexture guest;
            std::unique_ptr<GlTexture> texture;
            u32 framebuffer{}; //!< A framebuffer with the texture as the first color attachment, 0 until it's needed
            u64 lastUse{}; //!< The value of 'useCounter' the last time the render target was found or made, the one with the lowest value is the first to be destroyed
            u64 draws{}, clears{}, sampled{}, sampledRelaxed{}; //!< What happened to the render target since the last report of LogActivity()
            u64 totalDraws{}, totalClears{};
            bool presented{}; //!< If it was the image that was shown on the screen since the last report

            Entry(const GuestTexture &guest) : guest{guest} {}
        };

        std::vector<std::unique_ptr<Entry>> entries;

        struct DepthFramebuffer {
            std::array<const GlTexture *, 8> colors; //!< nullptr for the attachments that aren't used
            const GlTexture *depth; //!< nullptr for a framebuffer without depth
            u32 framebuffer;
        };
        std::vector<DepthFramebuffer> depthFramebuffers; //!< The framebuffers that have a depth attachment, they go away with the textures they use

        void DestroyDepthFramebuffers(const GlTexture *texture);
        std::vector<vk::Format> reportedFormats;

        static bool Matches(const GuestTexture &a, const GuestTexture &b);

        /**
         * @return If a texture of the guest that samples the memory of a render target can use the render target even if it isn't the same texture: the same memory, the same size and a format of the same
         *         size (the guest samples an sRGB render target as a normalized one and the other way, for example)
         */
        static bool Compatible(const GuestTexture &render, const GuestTexture &sampled);

        i64 lastReportMs{};
        u64 useCounter{};

        void Destroy(Entry &entry);

      public:
        ~GlRenderTargetCache();

        /**
         * @return The OpenGL ES texture of a render target (created if it doesn't exist), nullptr if the format isn't handled (it's written to the log once)
         */
        GlTexture *FindOrCreate(const GuestTexture &guest);

        /**
         * @return The render target that was created for a guest texture, nullptr if there isn't one
         */
        GlTexture *Find(const GuestTexture &guest);

        enum class Use { Draw, Clear, Sample, SampleRelaxed, Present };

        /**
         * @brief Counts what a render target is used for, LogActivity() writes it to the log
         */
        void NoteUse(const GlTexture *texture, Use use);

        /**
         * @return The render target that a texture of the guest can sample when no render target is the exact texture (see Compatible), nullptr if there isn't one
         */
        GlTexture *FindCompatible(const GuestTexture &sampled);

        /**
         * @brief Writes to the log (every 5 seconds) the render targets that were used, how many times, and the color of some of their pixels (it reads the texture back, so the log can say if an image is black)
         * @note Changes the read framebuffer binding
         */
        void LogActivity();

        /**
         * @brief Writes to the log the render targets that exist at the same memory as a texture of the guest that no render target matched (the first few times), so the difference can be seen
         */
        void LogMismatch(const GuestTexture &sampled);

        /**
         * @return A framebuffer with the texture as the first color attachment
         * @note The draw framebuffer binding may be changed (to the new framebuffer, if it had to be made), the read binding isn't
         * @note Throws skyline::exception if the framebuffer isn't complete
         */
        u32 Framebuffer(GlTexture &texture);

        /**
         * @return A framebuffer with a color attachment (nullptr for none) and a depth attachment (nullptr for none), both of them have to be render targets of this cache and at least one has to be given
         * @note The draw framebuffer binding may be changed (to the new framebuffer, if it had to be made), the read binding isn't
         * @note Throws skyline::exception if the framebuffer isn't complete
         */
        u32 Framebuffer(GlTexture *color, GlTexture *depth);

        /**
         * @brief Like the other overload, for several color attachments (the entries that are nullptr are left empty)
         */
        u32 Framebuffer(const std::array<GlTexture *, 8> &colors, GlTexture *depth);

        /**
         * @return The render target that was created for the guest memory that starts at 'address' (the memory of a buffer that is presented), nullptr if there isn't one
         */
        GlTexture *FindByAddress(const u8 *address);
    };
}
