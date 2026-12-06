// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <cstring>
#include <gpu/gl/gl_shader_test.h>
#include <gpu/interconnect/common/tsc.h>
#include "gl_draw.h"

namespace skyline::gpu::gl {
    namespace {
        /**
         * @brief The textures that the Vulkan interconnect bound for the pipeline of the last draw, they are written while it makes the descriptors and read right after, on the same thread (the thread of the guest GPU)
         */
        struct PublishedTextures {
            std::array<GlTextureBinding, DrawMaxTextureBindings> bindings;
            std::array<bool, DrawMaxTextureBindings> valid{};
            u32 count{};
        };

        thread_local PublishedTextures published;

        struct PublishedImages {
            std::array<GlImageBinding, DrawMaxTextureBindings> bindings;
            std::array<bool, DrawMaxTextureBindings> valid{};
            u32 count{};
        };

        thread_local PublishedImages publishedImages;

        struct PublishedDepth {
            bool valid{};
            GuestTexture guest;
        };

        thread_local PublishedDepth publishedDepth;
    }

    void PublishDepthTarget(TextureView *view) {
        if (!GlShaderTest::Get().IsEnabled())
            return;

        publishedDepth.valid = false;
        if (!view || !view->texture || !view->texture->guest || !view->texture->guest->format)
            return;

        publishedDepth.guest = *view->texture->guest;
        publishedDepth.valid = true;
    }

    bool GetPublishedDepthTarget(GuestTexture &guest) {
        if (!publishedDepth.valid)
            return false;
        guest = publishedDepth.guest;
        return true;
    }

    void BeginPublishTextures(u32 count) {
        if (!GlShaderTest::Get().IsEnabled())
            return;

        published.valid.fill(false);
        published.count = std::min<u32>(count, DrawMaxTextureBindings);
    }

    void PublishTextureBinding(u32 index, TextureView *view, const interconnect::TextureSamplerControl &control) {
        if (index >= DrawMaxTextureBindings || !GlShaderTest::Get().IsEnabled())
            return;

        if (index >= published.count)
            published.count = index + 1;

        published.valid[index] = false;
        if (!view || !view->texture || !view->texture->guest)
            return; // A texture that doesn't come from the guest memory (the null texture of the Vulkan interconnect)

        auto &binding{published.bindings[index]};
        binding.unit = index;
        binding.guest = *view->texture->guest;
        binding.swizzle = {static_cast<u8>(view->mapping.r), static_cast<u8>(view->mapping.g), static_cast<u8>(view->mapping.b), static_cast<u8>(view->mapping.a)};
        static_assert(sizeof(interconnect::TextureSamplerControl) == sizeof(binding.sampler));
        std::memcpy(binding.sampler.data(), &control, sizeof(binding.sampler));
        published.valid[index] = true;
    }

    void BeginPublishImages(u32 count) {
        if (!GlShaderTest::Get().IsEnabled())
            return;

        publishedImages.valid.fill(false);
        publishedImages.count = std::min<u32>(count, DrawMaxTextureBindings);
    }

    void PublishImageBinding(u32 index, TextureView *view, bool written) {
        if (index >= DrawMaxTextureBindings || !GlShaderTest::Get().IsEnabled())
            return;

        if (index >= publishedImages.count)
            publishedImages.count = index + 1;

        publishedImages.valid[index] = false;
        if (!view || !view->texture || !view->texture->guest)
            return;

        auto &binding{publishedImages.bindings[index]};
        binding.unit = index;
        binding.guest = *view->texture->guest;
        binding.written = written;
        publishedImages.valid[index] = true;
    }

    void CopyPublishedImages(std::vector<GlImageBinding> &out) {
        for (u32 i{}; i < publishedImages.count; i++)
            if (publishedImages.valid[i])
                out.push_back(publishedImages.bindings[i]);
    }

    void CopyPublishedTextures(std::vector<GlTextureBinding> &out) {
        for (u32 i{}; i < published.count; i++)
            if (published.valid[i])
                out.push_back(published.bindings[i]);
    }
}
