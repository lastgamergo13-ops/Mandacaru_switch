// SPDX-License-Identifier: MPL-2.0

#include <GLES3/gl32.h>
#include <common.h>
#include "gl_command_queue.h"
#include "gl_draw.h"

namespace skyline::gpu::gl {
    GlCommandQueue &GlCommandQueue::Get() {
        static GlCommandQueue queue;
        return queue;
    }

    void GlCommandQueue::Push(std::function<void(GlRenderContext &)> &&command) {
        std::scoped_lock lock{mutex};
        if (commands.size() >= MaxCommands) {
            if (!reportedDrop) {
                reportedDrop = true;
                LOGW("The OpenGL ES command queue is full ({} commands), the commands are dropped until the thread that presents frames runs them", MaxCommands);
            }
            return;
        }
        reportedDrop = false;
        commands.push_back(std::move(command));
    }

    void GlCommandQueue::Drain(GlRenderContext &context) {
        std::vector<std::function<void(GlRenderContext &)>> pending;
        {
            std::scoped_lock lock{mutex};
            pending.swap(commands);
        }

        u32 total{static_cast<u32>(pending.size())}, index{};
        static u32 failures{};
        for (auto &command : pending) {
            TraceDrain(++index, total);
            try {
                command(context);
            } catch (const std::exception &e) {
                // A command that can't be done (a framebuffer that isn't complete, a texture that can't be made) is skipped: the rest of the frame is still drawn and the emulator goes on
                failures++;
                if (failures <= 30 || failures % 1000 == 0)
                    LOGINF("OpenGL ES command {} of {} failed and was skipped ({} so far): {}", index, total, failures, e.what());
                while (glGetError() != GL_NO_ERROR) {}
            }
        }
        TraceDrain(0, 0);
    }
}
