// SPDX-License-Identifier: MPL-2.0

#include <algorithm>
#include <chrono>
#include <cmath>
#include <GLES3/gl32.h>
#include <common.h>
#include <fmt/format.h>
#include "gl_render_target_cache.h"

namespace skyline::gpu::gl {
    bool GlRenderTargetCache::Matches(const GuestTexture &a, const GuestTexture &b) {
        return !a.mappings.empty() && !b.mappings.empty() &&
            a.mappings.front().data() == b.mappings.front().data() && a.mappings.size() == b.mappings.size() &&
            a.dimensions == b.dimensions && a.format == b.format &&
            a.tileConfig.mode == b.tileConfig.mode && a.tileConfig.blockHeight == b.tileConfig.blockHeight && a.tileConfig.blockDepth == b.tileConfig.blockDepth && a.tileConfig.pitch == b.tileConfig.pitch &&
            a.viewType == b.viewType && a.layerCount == b.layerCount;
    }

    bool GlRenderTargetCache::Compatible(const GuestTexture &render, const GuestTexture &sampled) {
        return !render.mappings.empty() && !sampled.mappings.empty() &&
            render.mappings.front().data() == sampled.mappings.front().data() && render.dimensions == sampled.dimensions && render.format && sampled.format &&
            render.format->bpb == sampled.format->bpb && render.viewType == sampled.viewType && render.layerCount == sampled.layerCount;
    }

    GlTexture *GlRenderTargetCache::FindCompatible(const GuestTexture &sampled) {
        for (auto it{entries.rbegin()}; it != entries.rend(); ++it) { // The newest first
            if (Compatible((*it)->guest, sampled)) {
                (*it)->lastUse = ++useCounter;
                return (*it)->texture.get();
            }
        }
        return nullptr;
    }

    void GlRenderTargetCache::NoteUse(const GlTexture *texture, Use use) {
        for (auto &entry : entries) {
            if (entry->texture.get() != texture)
                continue;

            switch (use) {
                case Use::Draw:
                    entry->draws++;
                    entry->totalDraws++;
                    break;
                case Use::Clear:
                    entry->clears++;
                    entry->totalClears++;
                    break;
                case Use::Sample:
                    entry->sampled++;
                    break;
                case Use::SampleRelaxed:
                    entry->sampledRelaxed++;
                    break;
                case Use::Present:
                    entry->presented = true;
                    break;
            }
            return;
        }
    }

    void GlRenderTargetCache::LogMismatch(const GuestTexture &sampled) {
        static u32 logged{};
        if (logged >= 24 || sampled.mappings.empty() || !sampled.format)
            return;

        for (auto &entry : entries) {
            const auto &render{entry->guest};
            if (render.mappings.empty() || !render.format || render.mappings.front().data() != sampled.mappings.front().data())
                continue;

            logged++;
            LOGINF("OpenGL ES: a texture samples the memory of a render target but doesn't match it: sampled {}x{} {} (bpb {}, view type {}, {} layer(s), tiling {}, {} mapping(s)), render target {}x{} {} (bpb {}, view type {}, {} layer(s), tiling {}, {} mapping(s))",
                   sampled.dimensions.width, sampled.dimensions.height, vk::to_string(sampled.format->vkFormat), sampled.format->bpb, vk::to_string(sampled.viewType), sampled.layerCount, static_cast<u32>(sampled.tileConfig.mode), sampled.mappings.size(),
                   render.dimensions.width, render.dimensions.height, vk::to_string(render.format->vkFormat), render.format->bpb, vk::to_string(render.viewType), render.layerCount, static_cast<u32>(render.tileConfig.mode), render.mappings.size());
            return;
        }
    }

    void GlRenderTargetCache::LogActivity() {
        i64 nowMs{std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
        if (nowMs - lastReportMs < 5000)
            return;
        lastReportMs = nowMs;

        u64 approximateBytes{};
        for (auto &entry : entries)
            approximateBytes += static_cast<u64>(entry->texture->Width()) * entry->texture->Height() * std::max<u32>(entry->texture->Format().hostBytesPerPixel, 4);
        LOGINF("OpenGL ES render targets: {} in the cache, about {} MB", entries.size(), approximateBytes / (1024 * 1024));

        u32 reported{};
        for (auto &entry : entries) {
            if (!entry->draws && !entry->clears && !entry->sampled && !entry->sampledRelaxed && !entry->presented)
                continue;
            if (++reported > 14)
                break;

            // The color of 9 pixels (a 3x3 grid): enough to tell a black or a flat image from a real one
            std::string pixels;
            auto &texture{*entry->texture};
            bool readable{texture.Format().depthStencil == 0 && !texture.Format().isInteger};
            if (readable) {
                while (glGetError() != GL_NO_ERROR) {}
                glBindFramebuffer(GL_READ_FRAMEBUFFER, Framebuffer(texture));
                float sum[4]{};
                u32 type{texture.Format().type};
                bool isFloat{type == GL_FLOAT || type == GL_HALF_FLOAT || type == GL_UNSIGNED_INT_10F_11F_11F_REV}; // OpenGL ES only reads floats from floating point buffers, the rest is read as bytes
                for (u32 row{}; row < 3; row++) {
                    for (u32 column{}; column < 3; column++) {
                        float rgba[4]{};
                        GLint x{static_cast<GLint>((column * 2 + 1) * texture.Width() / 6)}, y{static_cast<GLint>((row * 2 + 1) * texture.Height() / 6)};
                        if (isFloat) {
                            glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, rgba);
                        } else {
                            u8 bytes[4]{};
                            glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
                            for (u32 i{}; i < 4; i++)
                                rgba[i] = static_cast<float>(bytes[i]) / 255.0f;
                        }
                        for (u32 i{}; i < 4; i++)
                            sum[i] += rgba[i] / 9.0f;
                        if (row == 1 && column == 1)
                            pixels += fmt::format("center ({:.3f}, {:.3f}, {:.3f}, {:.3f}), ", rgba[0], rgba[1], rgba[2], rgba[3]);
                    }
                }
                pixels += fmt::format("average of 9 ({:.3f}, {:.3f}, {:.3f}, {:.3f})", sum[0], sum[1], sum[2], sum[3]);
                if (glGetError() != GL_NO_ERROR)
                    pixels = "the pixels couldn't be read";
            } else {
                pixels = "not read (depth or integer format)";
            }

            LOGINF("OpenGL ES render target {}x{} {} at {}: {} draw(s), {} clear(s), sampled {} time(s) ({} through a compatible format), {}{}", texture.Width(), texture.Height(), vk::to_string(entry->guest.format->vkFormat),
                   fmt::ptr(entry->guest.mappings.front().data()), entry->draws, entry->clears, entry->sampled + entry->sampledRelaxed, entry->sampledRelaxed, pixels, entry->presented ? " <- the image that is presented" : "");
            entry->draws = entry->clears = entry->sampled = entry->sampledRelaxed = 0;
            entry->presented = false;
        }
    }

    void GlRenderTargetCache::DestroyDepthFramebuffers(const GlTexture *texture) {
        std::erase_if(depthFramebuffers, [&](DepthFramebuffer &framebuffer) {
            bool uses{framebuffer.depth == texture};
            for (auto color : framebuffer.colors)
                uses = uses || color == texture;
            if (!uses)
                return false;
            glDeleteFramebuffers(1, &framebuffer.framebuffer);
            return true;
        });
    }

    void GlRenderTargetCache::Destroy(Entry &entry) {
        DestroyDepthFramebuffers(entry.texture.get());
        if (entry.framebuffer)
            glDeleteFramebuffers(1, &entry.framebuffer);
        entry.framebuffer = 0;
        entry.texture.reset();
    }

    GlRenderTargetCache::~GlRenderTargetCache() {
        for (auto &entry : entries)
            Destroy(*entry);
    }

    GlTexture *GlRenderTargetCache::FindOrCreate(const GuestTexture &guest) {
        for (auto &entry : entries) {
            if (Matches(entry->guest, guest)) {
                entry->lastUse = ++useCounter;
                return entry->texture.get();
            }
        }

        if (!GetGlFormat(guest.format->vkFormat)) {
            if (std::ranges::find(reportedFormats, guest.format->vkFormat) == reportedFormats.end()) {
                reportedFormats.push_back(guest.format->vkFormat);
                LOGINF("OpenGL ES backend: the render target format {} isn't handled yet", vk::to_string(guest.format->vkFormat));
            }
            return nullptr;
        }

        if (entries.size() >= MaxEntries) {
            // The one that was used the longest ago (the ones that a frame uses again and again stay)
            auto oldest{std::ranges::min_element(entries, [](const auto &a, const auto &b) { return a->lastUse < b->lastUse; })};
            Destroy(**oldest);
            entries.erase(oldest);
        }

        auto entry{std::make_unique<Entry>(guest)};
        entry->lastUse = ++useCounter;
        entry->texture = std::make_unique<GlTexture>(guest);
        static u32 created{};
        if (created++ < 80 || created % 500 == 0) // Games that use a lot of small render targets make thousands of them
            LOGINF("OpenGL ES backend: render target {}x{} {} created ({} so far)", guest.dimensions.width, guest.dimensions.height, vk::to_string(guest.format->vkFormat), created);
        entries.push_back(std::move(entry));
        return entries.back()->texture.get();
    }

    GlTexture *GlRenderTargetCache::Find(const GuestTexture &guest) {
        for (auto &entry : entries) {
            if (Matches(entry->guest, guest)) {
                entry->lastUse = ++useCounter;
                return entry->texture.get();
            }
        }
        return nullptr;
    }

    u32 GlRenderTargetCache::Framebuffer(GlTexture &texture) {
        for (auto &entry : entries) {
            if (entry->texture.get() != &texture)
                continue;

            if (!entry->framebuffer) {
                // Only the draw binding is used to make it (and it's left bound to the new framebuffer): binding both would change the read framebuffer that the caller may have bound already
                glGenFramebuffers(1, &entry->framebuffer);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, entry->framebuffer);
                if (texture.Target() == GL_TEXTURE_2D)
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.Name(), 0);
                else
                    glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture.Name(), 0, 0);

                auto status{glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)};
                if (status != GL_FRAMEBUFFER_COMPLETE)
                    throw exception("The OpenGL ES framebuffer of a render target ({}x{} {}) isn't complete: 0x{:X}", texture.Width(), texture.Height(), vk::to_string(texture.Guest().format->vkFormat), status);
            }
            return entry->framebuffer;
        }

        throw exception("The OpenGL ES texture isn't a render target");
    }

    u32 GlRenderTargetCache::Framebuffer(GlTexture *color, GlTexture *depth) {
        std::array<GlTexture *, 8> colors{};
        colors[0] = color;
        return Framebuffer(colors, depth);
    }

    u32 GlRenderTargetCache::Framebuffer(const std::array<GlTexture *, 8> &colors, GlTexture *depth) {
        size_t colorCount{};
        for (auto color : colors)
            colorCount += color != nullptr;

        if (!depth && colorCount == 1 && colors[0])
            return Framebuffer(*colors[0]); // The framebuffer that every render target has

        for (auto &framebuffer : depthFramebuffers) {
            bool same{framebuffer.depth == depth};
            for (size_t i{}; same && i < colors.size(); i++)
                same = framebuffer.colors[i] == colors[i];
            if (same)
                return framebuffer.framebuffer;
        }

        u32 framebuffer{};
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);

        auto attach{[](GLenum attachment, GlTexture &texture) {
            if (texture.Target() == GL_TEXTURE_2D)
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_2D, texture.Name(), 0);
            else
                glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, attachment, texture.Name(), 0, 0);
        }};
        for (size_t i{}; i < colors.size(); i++)
            if (colors[i])
                attach(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(i), *colors[i]);
        if (depth)
            attach(depth->Format().depthStencil == 2 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, *depth);

        auto status{glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)};
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &framebuffer);
            throw exception("The OpenGL ES framebuffer of {} color render target(s) and {} isn't complete: 0x{:X}", colorCount, depth ? vk::to_string(depth->Guest().format->vkFormat) : "no depth target", status);
        }

        DepthFramebuffer entry{};
        for (size_t i{}; i < colors.size(); i++)
            entry.colors[i] = colors[i];
        entry.depth = depth;
        entry.framebuffer = framebuffer;
        depthFramebuffers.push_back(entry);
        return framebuffer;
    }

    GlTexture *GlRenderTargetCache::FindByAddress(const u8 *address) {
        for (auto it{entries.rbegin()}; it != entries.rend(); ++it) // The newest first
            if (!(*it)->guest.mappings.empty() && (*it)->guest.mappings.front().data() == address)
                return (*it)->texture.get();
        return nullptr;
    }
}
