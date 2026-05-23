// SPDX-License-Identifier: GPL-3.0-or-later
//
// Libretro HW (OpenGL ES) bridge.
//
// Threading model
// ---------------
// EKA2L1's standalone Qt/Android frontends use *three* threads:
//
//   * UI thread — Qt event loop or Android Looper.
//   * Graphics thread — owns the GL context, runs `graphics_driver->run()`
//     in an infinite loop, draining the GL command queue as fast as the
//     OS thread fills it.
//   * OS thread — runs `symsys->loop()` continuously. Symbian's window
//     server animation_scheduler periodically calls `scr->redraw(driver)`
//     from inside that loop, which enqueues GL commands without ever
//     blocking on the graphics thread.
//
// In libretro the GLES context is owned by the frontend's video thread and
// is only valid inside `retro_run`/`context_reset`/`context_destroy`. We
// therefore collapse "graphics thread + UI thread" onto the libretro main
// thread: every `retro_run` we drain whatever the OS thread has queued and
// composite the latest screen onto the HW framebuffer.
//
// Critically we never wait for the OS thread to finish a redraw, never
// force a redraw flag from libretro, and never call `glFinish()`. All
// three of those were per-frame stalls that capped throughput well below
// 60 FPS on iOS even when the actual ARM emulation had headroom.

#include "libretro_video.h"
#include "libretro_emu_window.h" // libretro_emu_window methods used by sync_swapchain_size_from_geometry
#include "libretro_internal.h"
#include "libretro_screen.h"

#include <drivers/graphics/backend/ogl/graphics_ogl.h>
#include <drivers/graphics/graphics.h>
#include <drivers/graphics/libretro_hw_framebuffer.h>
#include <system/epoc.h>

#include <glad/glad.h>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace eka2l1::libretro {

retro_hw_render_callback hw_render = {};

namespace {

void log_libretro_shader_paths_once() {
    static bool logged = false;
    if (logged) {
        return;
    }
    logged = true;

    char cwd[512] = {};
    if (getcwd(cwd, sizeof(cwd))) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] GL cwd=%s\n", cwd);
    }

    const char *probe = "resources/sprite_norm.frag";
    struct stat probe_st{};
    const bool probe_ok = (stat(probe, &probe_st) == 0) && S_ISREG(probe_st.st_mode);
    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] shader probe %s: %s\n",
        probe, probe_ok ? "OK" : "MISSING");
}

void refresh_hw_framebuffer_binding() {
    if (!eka2l1::drivers::libretro_hw::get_current_framebuffer) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return;
    }

    const GLuint fbo = static_cast<GLuint>(
        eka2l1::drivers::libretro_hw::get_current_framebuffer());
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
}

void sync_swapchain_size_from_geometry(core_state &st) {
    if (st.fb_width == 0 || st.fb_height == 0 || !st.window) {
        return;
    }

    st.window->resize(st.fb_width, st.fb_height);
}

bool load_gles_glads() {
    GLADloadproc proc = nullptr;
    if (hw_render.get_proc_address) {
        proc = reinterpret_cast<GLADloadproc>(hw_render.get_proc_address);
    }
    if (!proc) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] no GL proc loader (hw_render.get_proc_address is NULL)\n");
        return false;
    }
    if (!gladLoadGLES2Loader(proc)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR, "[eka2l1-lr] gladLoadGLES2Loader() failed\n");
        return false;
    }
    return true;
}

void context_reset_thunk() {
    on_context_reset();
}

void context_destroy_thunk() {
    on_context_destroy();
}

std::size_t pump_graphics_on_main_thread(core_state &st) {
    if (!st.graphics_driver) {
        return 0;
    }

    auto *ogl = dynamic_cast<eka2l1::drivers::ogl_graphics_driver *>(st.graphics_driver.get());
    if (!ogl) {
        return 0;
    }

    return ogl->pump_pending_commands();
}

} // namespace

std::size_t pump_all_pending_graphics(core_state &st) {
    std::size_t total = 0;

    for (;;) {
        const std::size_t batch = pump_graphics_on_main_thread(st);
        if (batch == 0) {
            break;
        }
        total += batch;
    }

    return total;
}

bool init_hw_render() {
    if (!env_cb) {
        return false;
    }

    std::memset(&hw_render, 0, sizeof(hw_render));
    hw_render.context_type       = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major      = 3;
    hw_render.version_minor      = 0;
    hw_render.context_reset      = context_reset_thunk;
    hw_render.context_destroy    = context_destroy_thunk;
    hw_render.depth              = false;
    hw_render.stencil            = false;
    hw_render.bottom_left_origin = true;
    hw_render.cache_context      = true;

    if (!env_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] frontend rejected GLES3 HW render callback\n");
        return false;
    }
    return true;
}

void on_context_reset() {
    auto &st = state();

    EKA2L1_LR_TRACE("on_context_reset: enter (main thread)");
    {
        std::lock_guard<std::mutex> guard(st.lock);

        if (!load_gles_glads()) {
            st.gl_ready = false;
            EKA2L1_LR_TRACE("on_context_reset: GLAD load failed");
            return;
        }

        eka2l1::drivers::window_system_info wsi{};
        st.graphics_driver = std::make_unique<eka2l1::drivers::ogl_graphics_driver>(wsi);

        if (!st.graphics_driver) {
            st.gl_ready = false;
            EKA2L1_LR_TRACE("on_context_reset: graphics driver null");
            return;
        }

        st.graphics_driver->set_display_hook([]() {
            // Libretro composites the FBO; no platform swap_buffers.
        });

        if (st.symsys) {
            st.symsys->set_graphics_driver(st.graphics_driver.get());
        }

        if (hw_render.get_current_framebuffer) {
            eka2l1::drivers::libretro_hw::get_current_framebuffer =
                reinterpret_cast<eka2l1::drivers::libretro_hw::get_current_framebuffer_fn>(
                    hw_render.get_current_framebuffer);
            const std::uintptr_t fbo =
                eka2l1::drivers::libretro_hw::get_current_framebuffer();
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] HW FBO handle=0x%llx (from frontend get_current_framebuffer)\n",
                static_cast<unsigned long long>(fbo));
        } else {
            eka2l1::drivers::libretro_hw::get_current_framebuffer = nullptr;
            EKA2L1_LR_LOG(RETRO_LOG_WARN,
                "[eka2l1-lr] hw_render.get_current_framebuffer is NULL — "
                "compositing uses default framebuffer 0\n");
        }

        st.gl_ready = true;
        log_libretro_shader_paths_once();

        if (st.symsys && st.stage_two_done) {
            register_screen_present_callbacks(st.symsys.get());
        }
    }
    EKA2L1_LR_TRACE("on_context_reset: leave gl_ready=1");
}

void on_context_destroy() {
    auto &st = state();
    EKA2L1_LR_TRACE("on_context_destroy: enter");

    {
        std::lock_guard<std::mutex> guard(st.lock);
        if (st.graphics_driver) {
            st.graphics_driver->abort();
        }
        if (st.symsys) {
            st.symsys->set_graphics_driver(nullptr);
        }
        st.graphics_driver.reset();
        st.gl_ready = false;
        eka2l1::drivers::libretro_hw::get_current_framebuffer = nullptr;
    }

    EKA2L1_LR_TRACE("on_context_destroy: leave");
}

void render_frame() {
    auto &st = state();
    if (!video_cb) {
        EKA2L1_LR_TRACE("render_frame: skip (no video_cb)");
        return;
    }

    refresh_hw_framebuffer_binding();
    sync_swapchain_size_from_geometry(st);

    auto *ogl_drv = dynamic_cast<eka2l1::drivers::ogl_graphics_driver *>(
        st.graphics_driver.get());

    // Immediate-submit lets the main thread service its OWN sync commands
    // (create_bitmap for dsa_texture etc.) inline instead of round-tripping
    // through the GL command queue.
    if (ogl_drv) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(true);
    }

    // Drain everything the OS thread queued since the last `retro_run`.
    // Symbian's animation_scheduler runs `scr->redraw()` from inside
    // `symsys->loop()` whenever apps request a redraw; those commands sit
    // in the queue until we pump them here. This is the libretro
    // equivalent of `graphics_driver->run()` in Qt/Android.
    pump_all_pending_graphics(st);

    // CPU-buffer (DSA) games don't go through WServ; we mirror their
    // chunk into dsa_texture and blit it onto screen_texture so the
    // composite below can stay rate-agnostic. The function early-outs
    // when the buffer hasn't changed (bit-identical to the last upload)
    // — that's the common case for static frames and is essentially free.
    upload_cpu_screen_buffer_to_gpu();

    // Composite latest screen_texture onto the libretro HW framebuffer.
    refresh_hw_framebuffer_binding();
    composite_screen_to_hw_fbo();

    if (ogl_drv) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(false);
    }

    // Reset GL bindings the frontend cares about. This used to be followed
    // by `glFinish()` "just in case" — that single call cost 5–10 ms per
    // frame on iOS GLES because it serialises the entire GPU pipeline.
    // RetroArch already handles framebuffer ownership transitions; an
    // implicit driver flush at video_cb is sufficient.
    refresh_hw_framebuffer_binding();
    glViewport(0, 0,
        static_cast<GLsizei>(st.fb_width), static_cast<GLsizei>(st.fb_height));
    glUseProgram(0);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);

    video_cb(RETRO_HW_FRAME_BUFFER_VALID, st.fb_width, st.fb_height, 0);
}

} // namespace eka2l1::libretro
