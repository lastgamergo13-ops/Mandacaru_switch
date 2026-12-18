// SPDX-License-Identifier: MPL-2.0

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <vector>
#include <common/trap_manager.h>
#include "gl_guest_memory.h"
#include "gl_texture.h"

namespace skyline::gpu::gl {
    /**
     * @brief The OpenGL ES textures of the guest textures that are in use: a texture is created the first time it's asked for and uploaded again when the guest CPU wrote to its memory
     * @note The guest writes are detected with the same traps that the Vulkan textures use (write protection of the guest mappings), the data is read from a mirror of the memory that has no traps
     * @note Textures that the GPU writes (render targets) aren't handled here yet: their contents live in the OpenGL ES texture and they need to be copied back to the guest memory when the CPU reads it
     * @note Every function **must** be called with the OpenGL ES context current on the calling thread
     */
    class GlTextureCache {
      private:
        struct Entry {
            GuestTexture guest;
            std::shared_ptr<GlTexture> texture;
            GuestMirror mirror;
            std::optional<TrapHandle> trap;
            std::atomic<bool> dirty{true}; //!< If the guest CPU wrote to the memory of the texture since it was uploaded
            u64 lastUse{}; //!< The value of 'useCounter' the last time the texture was asked for, the one with the lowest value is destroyed first when the cache is over its budget
            size_t hostBytes{}; //!< An estimate of the memory that the OpenGL ES texture takes

            Entry(const GuestTexture &guest) : guest{guest} {}
        };

        const DeviceState &state;
        std::vector<std::shared_ptr<Entry>> entries;
        u64 useCounter{};
        size_t totalHostBytes{};
        static constexpr size_t HostBudget{448ULL * 1024 * 1024}; //!< The textures that were used the longest ago are destroyed past this (the games ask for thousands of textures and the process is killed when it takes too much memory)

        static bool Matches(const GuestTexture &a, const GuestTexture &b);

        void Synchronize(Entry &entry);

        void Destroy(Entry &entry);

      public:
        GlTextureCache(const DeviceState &state);

        ~GlTextureCache();

        /**
         * @return The OpenGL ES texture of a guest texture with the guest memory contents uploaded, it's created if it doesn't exist
         * @note Throws skyline::exception if the texture isn't handled (see GlTexture)
         */
        std::shared_ptr<GlTexture> FindOrCreate(const GuestTexture &guest);

        /**
         * @brief Destroys every texture
         */
        void Clear();

        /**
         * @brief Marks the textures that are made from memory that the host wrote as changed, so they are uploaded again the next time they are asked for
         */
        void InvalidateRanges(const std::vector<std::pair<const u8 *, size_t>> &ranges);
    };
}
