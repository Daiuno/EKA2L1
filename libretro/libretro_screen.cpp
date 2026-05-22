// SPDX-License-Identifier: GPL-3.0-or-later
//
// Mirrors Android's screen_redraw_callback: Symbian draws into an offscreen
// texture in screen::redraw(), then we composite that texture to the libretro
// HW framebuffer (swapchain).

#include "libretro_screen.h"
#include "libretro_emu_window.h"
#include "libretro_host.h"
#include "libretro_internal.h"

#include <libretro.h>

#include <glad/glad.h>

#include <common/algorithm.h>
#include <config/config.h>
#include <drivers/graphics/backend/ogl/graphics_ogl.h>
#include <services/window/common.h>
#include <drivers/graphics/graphics.h>
#include <drivers/itc.h>
#include <kernel/kernel.h>
#include <services/window/screen.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace eka2l1::libretro {

namespace {

struct screen_callback_entry {
    epoc::screen *screen = nullptr;
    std::size_t   handle = 0;
};

std::vector<screen_callback_entry> g_screen_callbacks;
std::atomic<std::uint64_t> g_present_callback_count{0};

struct cpu_screen_snapshot {
    std::vector<std::uint8_t> data;
    std::vector<std::uint8_t> rgba_upload;
    eka2l1::vec2              screen_size{0, 0};
    epoc::display_mode        disp_mode = epoc::display_mode::color16m;
    float                     rotation_draw = 0.0f;
    eka2l1::rect              source_rect{{0, 0}, {0, 0}};
    eka2l1::rect              dest_rect{{0, 0}, {0, 0}};
    bool                      valid = false;
};

bool try_snapshot_cpu_screen(epoc::screen *scr, cpu_screen_snapshot &out) {
    if (!scr || !scr->screen_buffer_chunk) {
        return false;
    }

    const epoc::config::screen_mode &mode_info = scr->current_mode();
    const eka2l1::vec2 screen_size = mode_info.size;
    if (screen_size.x <= 0 || screen_size.y <= 0) {
        return false;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(25);

    while (std::chrono::steady_clock::now() < deadline) {
        pump_all_pending_graphics(state());

        std::unique_lock<std::mutex> buffer_guard(scr->screen_mutex, std::try_to_lock);
        if (!buffer_guard.owns_lock()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        if (!scr->screen_buffer_chunk) {
            return false;
        }

        const std::size_t buffer_size =
            static_cast<std::size_t>(screen_size.x * screen_size.y * 4);
        const std::uint8_t *px = scr->screen_buffer_ptr();
        out.data.assign(px, px + buffer_size);

        // Symbian WServ buffers are often BGRX (alpha byte 0). GLES sprite shader
        // multiplies by texture alpha — zero alpha draws invisible (FBO stays A0).
        for (std::size_t i = 3; i < out.data.size(); i += 4) {
            out.data[i] = 255;
        }

        // iOS GLES often rejects glTexSubImage2D(GL_BGRA); upload as RGBA.
        out.rgba_upload.resize(out.data.size());
        for (std::size_t i = 0; i < out.data.size(); i += 4) {
            out.rgba_upload[i + 0] = out.data[i + 2];
            out.rgba_upload[i + 1] = out.data[i + 1];
            out.rgba_upload[i + 2] = out.data[i + 0];
            out.rgba_upload[i + 3] = out.data[i + 3];
        }

        out.screen_size = screen_size;
        out.disp_mode = scr->disp_mode;
        out.rotation_draw =
            ((mode_info.rotation == 90) || (mode_info.rotation == 180)) ? 180.0f : 0.0f;
        out.source_rect = eka2l1::rect{{0, 0}, screen_size};
        out.dest_rect = out.source_rect;
        if (out.rotation_draw != 0.0f) {
            out.dest_rect.top = out.dest_rect.size;
        }
        out.dest_rect.scale(scr->display_scale_factor);
        out.valid = true;
        return true;
    }

    return false;
}

void append_cpu_draw_commands(eka2l1::drivers::graphics_command_builder &builder, epoc::screen *scr,
    const cpu_screen_snapshot &cpu, const bool target_hw_fbo, const eka2l1::vec2 &hw_dest_size) {
    if (!cpu.valid || !scr->dsa_texture) {
        return;
    }

    const char *data_ptr = reinterpret_cast<const char *>(
        cpu.rgba_upload.empty() ? cpu.data.data() : cpu.rgba_upload.data());
    const std::size_t buffer_size =
        cpu.rgba_upload.empty() ? cpu.data.size() : cpu.rgba_upload.size();

    builder.update_bitmap(scr->dsa_texture, data_ptr, buffer_size, {0, 0}, cpu.screen_size,
        static_cast<std::size_t>(cpu.screen_size.x));

    auto &st = state();
    const auto filter = (st.config && st.config->nearest_neighbor_filtering)
        ? eka2l1::drivers::filter_option::nearest
        : eka2l1::drivers::filter_option::linear;

    // Match dispatch/screen.cpp CPU upload (no blend — avoids zero-alpha discard).
    builder.set_feature(eka2l1::drivers::graphics_feature::clipping, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::blend, false);
    builder.set_texture_filter(scr->dsa_texture, true, filter);
    builder.set_texture_filter(scr->dsa_texture, false, filter);

    eka2l1::rect hw_dest{{0, 0}, hw_dest_size};
    if (target_hw_fbo) {
        builder.draw_bitmap(scr->dsa_texture, 0, hw_dest, cpu.source_rect, eka2l1::vec2(0, 0),
            cpu.rotation_draw, 0);
    } else {
        builder.bind_bitmap(scr->screen_texture);
        builder.draw_bitmap(scr->dsa_texture, 0, cpu.dest_rect, cpu.source_rect, eka2l1::vec2(0, 0),
            cpu.rotation_draw, 0);
        builder.bind_bitmap(0);
    }
}

void present_screen_to_swapchain(core_state &st, epoc::screen *scr) {
    if (!scr || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    if (!scr->screen_texture) {
        return;
    }

    const std::uint32_t win_w = st.window ? st.window->width() : st.fb_width;
    const std::uint32_t win_h = st.window ? st.window->height() : st.fb_height;
    if (win_w == 0 || win_h == 0) {
        return;
    }

    // GLES HW FBO on iOS/RetroArch: use the same draw_bitmap+present path as Android.
    // Direct glBlitFramebuffer from the screen bitmap FBO often leaves the frontend FBO
    // black (format/attachment mismatch); queued draw_bitmap is pumped on the main thread.
#if !defined(EKA2L1_LIBRETRO)
    if (auto *ogl = dynamic_cast<eka2l1::drivers::ogl_graphics_driver *>(st.graphics_driver.get())) {
        if (ogl->blit_screen_bitmap_to_swapchain(scr->screen_texture,
                static_cast<int>(win_w), static_cast<int>(win_h))) {
            static bool logged_blit = false;
            if (!logged_blit) {
                logged_blit = true;
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] composite: FBO blit to HW framebuffer (handle=0x%llx)\n",
                    static_cast<unsigned long long>(scr->screen_texture));
            }
            return;
        }
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] composite: FBO blit failed, falling back to draw_bitmap path\n");
    }
#endif

    auto &crr_mode = scr->current_mode();
    eka2l1::vec2 scr_size = crr_mode.size;
    if (scr_size.x <= 0 || scr_size.y <= 0) {
        return;
    }

    eka2l1::drivers::graphics_command_builder builder;
    const eka2l1::vec2 swapchain_size(static_cast<int>(win_w), static_cast<int>(win_h));

    builder.set_swapchain_size(swapchain_size);
    builder.bind_bitmap(0);

    builder.set_feature(eka2l1::drivers::graphics_feature::cull, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::depth_test, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::blend, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::clipping, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::stencil_test, false);

    const eka2l1::rect viewport{{0, 0}, swapchain_size};
    builder.set_viewport(viewport);
    builder.clear({0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
        eka2l1::drivers::draw_buffer_bit_color_buffer);

    scr->set_native_scale_factor(st.graphics_driver.get(), 1.0f, 1.0f);

    cpu_screen_snapshot cpu{};
    const bool have_cpu = try_snapshot_cpu_screen(scr, cpu);
    bool drew_cpu = false;

#if defined(EKA2L1_LIBRETRO)
    if (have_cpu && scr->dsa_texture) {
        append_cpu_draw_commands(builder, scr, cpu, true, swapchain_size);
        drew_cpu = true;
    }
#endif

    if (!drew_cpu) {
        eka2l1::rect src{{0, 0}, scr_size};
        eka2l1::rect dest{{0, 0}, swapchain_size};

        if (scr->ui_rotation % 180 != 0) {
            std::swap(dest.size.x, dest.size.y);
            std::swap(src.size.x, src.size.y);
        }

        src.size.x = static_cast<int>(src.size.x * scr->display_scale_factor);
        src.size.y = static_cast<int>(src.size.y * scr->display_scale_factor);

        const auto filter = (st.config && st.config->nearest_neighbor_filtering)
            ? eka2l1::drivers::filter_option::nearest
            : eka2l1::drivers::filter_option::linear;

        builder.set_texture_filter(scr->screen_texture, true, filter);
        builder.set_texture_filter(scr->screen_texture, false, filter);
        builder.draw_bitmap(scr->screen_texture, 0, dest, src, eka2l1::vec2(0, 0),
            static_cast<float>(scr->ui_rotation), 0);
    }

    builder.present(nullptr);
    eka2l1::drivers::command_list list = builder.retrieve_command_list();
    if (list.size_ > 0) {
        st.graphics_driver->submit_command_list(list);
    }

    static bool logged_draw = false;
    if (!logged_draw) {
        logged_draw = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] composite: %s to HW FBO %ux%u (screen %dx%d, dsa=0x%llx)\n",
            drew_cpu ? "CPU/dsa draw_bitmap" : "screen_texture draw_bitmap",
            win_w, win_h, scr_size.x, scr_size.y,
            static_cast<unsigned long long>(scr->dsa_texture));
    }
}

void on_screen_redraw(void *userdata, epoc::screen *scr, bool /*is_dsa*/) {
    (void)userdata;
    (void)scr;
    // Libretro composites on the main thread in render_frame(); presenting
    // here would queue GL from the OS thread and race the pump order.
    ++g_present_callback_count;
}

} // namespace

void unregister_screen_present_callbacks() {
    for (const auto &entry : g_screen_callbacks) {
        if (entry.screen) {
            entry.screen->remove_screen_redraw_callback(entry.handle);
        }
    }
    g_screen_callbacks.clear();
}

void register_screen_present_callbacks(eka2l1::system *sys) {
    unregister_screen_present_callbacks();

    if (!sys) {
        return;
    }

    auto *kern = sys->get_kernel_system();
    if (!kern) {
        return;
    }

    auto *winserv = reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(sys->get_symbian_version_use())));

    auto &st = state();
    if (!winserv || !st.graphics_driver) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] screen callbacks: winserv or graphics driver missing\n");
        return;
    }

    for (epoc::screen *scr = winserv->get_screens(); scr; scr = scr->next) {
        const std::size_t handle = scr->add_screen_redraw_callback(&st, on_screen_redraw);
        g_screen_callbacks.push_back({scr, handle});

        auto &mode = scr->current_mode();
        if (mode.size.x > 0 && mode.size.y > 0) {
            st.fb_width  = static_cast<std::uint32_t>(mode.size.x);
            st.fb_height = static_cast<std::uint32_t>(mode.size.y);
            if (st.window) {
                st.window->resize(st.fb_width, st.fb_height);
            }
        }
    }

    publish_video_geometry_to_frontend();

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] registered %zu screen present callback(s)\n",
        g_screen_callbacks.size());
}

void publish_video_geometry_to_frontend() {
    auto &st = state();
    if (!env_cb || st.fb_width == 0 || st.fb_height == 0) {
        return;
    }

    struct retro_game_geometry geom{};
    geom.base_width  = st.fb_width;
    geom.base_height = st.fb_height;
    // Match base size so the frontend HW FBO is not much larger than our
    // compositing viewport (avoids a tiny picture in a huge black buffer).
    geom.max_width  = st.fb_width;
    geom.max_height = st.fb_height;
    geom.aspect_ratio =
        static_cast<float>(st.fb_width) / static_cast<float>(st.fb_height);

    if (env_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geom)) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] SET_GEOMETRY %ux%u (base=max)\n",
            st.fb_width, st.fb_height);
    }
}

std::uint64_t present_callback_count() {
    return g_present_callback_count.load(std::memory_order_relaxed);
}

static epoc::screen *get_display_screen(eka2l1::kernel_system *kern) {
    auto *winserv = reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(kern->get_epoc_version())));

    if (!winserv) {
        return nullptr;
    }

    epoc::screen *scr = winserv->get_current_focus_screen();
    if (!scr) {
        scr = winserv->get_screen(0);
    }

    return scr;
}

void upload_cpu_screen_buffer_to_gpu() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    epoc::screen *scr = get_display_screen(kern);
    if (!scr || !scr->screen_buffer_chunk || !scr->screen_texture) {
        return;
    }

    if (!scr->dsa_texture) {
        static bool logged_skip = false;
        if (!logged_skip) {
            logged_skip = true;
            EKA2L1_LR_TRACE("upload_cpu_screen: skip (dsa_texture not ready)");
        }
        return;
    }

    cpu_screen_snapshot cpu{};
    if (!try_snapshot_cpu_screen(scr, cpu)) {
        EKA2L1_LR_TRACE("upload_cpu_screen: screen_mutex busy (OS redraw)");
        return;
    }

    eka2l1::drivers::graphics_command_builder builder;
    append_cpu_draw_commands(builder, scr, cpu, false, {0, 0});

    eka2l1::drivers::command_list list = builder.retrieve_command_list();
    if (list.size_ > 0) {
        st.graphics_driver->submit_command_list(list);
    }

    static std::uint64_t upload_serial = 0;
    static std::uint64_t last_hash = 0;
    ++upload_serial;
    if (upload_serial <= 5 || (upload_serial % 300) == 0) {
        std::uint64_t hash = 1469598103934665603ULL;
        for (std::size_t i = 0; i < cpu.rgba_upload.size(); i += 257) {
            hash ^= cpu.rgba_upload[i];
            hash *= 1099511628211ULL;
        }

        const std::size_t mid =
            (static_cast<std::size_t>(cpu.screen_size.y / 2) *
                static_cast<std::size_t>(cpu.screen_size.x) +
                static_cast<std::size_t>(cpu.screen_size.x / 2)) * 4;
        const std::uint8_t *rgba_mid = (mid + 3 < cpu.rgba_upload.size())
            ? (cpu.rgba_upload.data() + mid)
            : cpu.rgba_upload.data();
        const bool changed = (hash != last_hash);
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] screen digest #%llu: hash=0x%llx changed=%d center=R%d G%d B%d A%d "
            "size=%dx%d present_cb=%llu\n",
            static_cast<unsigned long long>(upload_serial),
            static_cast<unsigned long long>(hash), changed ? 1 : 0,
            rgba_mid[0], rgba_mid[1], rgba_mid[2], rgba_mid[3],
            cpu.screen_size.x, cpu.screen_size.y,
            static_cast<unsigned long long>(present_callback_count()));
        last_hash = hash;
    }

    EKA2L1_LR_TRACE("upload_cpu_screen: submitted");
}

void wait_for_dsa_texture_ready() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    epoc::screen *scr = get_display_screen(kern);
    if (!scr || scr->dsa_texture) {
        return;
    }

    for (int retry = 0; retry < 32 && !scr->dsa_texture; ++retry) {
        pump_all_pending_graphics(st);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void composite_screen_to_hw_fbo() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    epoc::screen *scr = get_display_screen(kern);
    if (!scr) {
        return;
    }
    if (!scr->screen_texture) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] composite: waiting for screen_texture (OS redraw)\n");
        }
        return;
    }

    present_screen_to_swapchain(st, scr);
}

void drive_display_frame_on_os_thread() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    auto *winserv = reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(kern->get_epoc_version())));

    if (!winserv) {
        return;
    }

    epoc::screen *scr = winserv->get_current_focus_screen();
    if (!scr) {
        scr = winserv->get_screen(0);
    }
    if (!scr) {
        return;
    }

    // Libretro has no Android surfaceRedrawNeeded; Symbian only sets redraw
    // flags when the window server asks. Drive redraw every loop so the
    // screen bitmap is created and kept up to date.
    const std::uint32_t redraw_flags =
        epoc::screen::FLAG_SERVER_REDRAW_PENDING | epoc::screen::FLAG_CLIENT_REDRAW_PENDING;
    const bool pending = (scr->flags_ & redraw_flags) != 0;
    const bool needs_texture = (scr->screen_texture == 0);

    if (!pending && !needs_texture) {
        scr->flags_ |= epoc::screen::FLAG_SERVER_REDRAW_PENDING;
    }

    kern->lock();
    {
        const std::lock_guard<std::mutex> guard(scr->screen_mutex);
        scr->redraw(st.graphics_driver.get());
    }
    kern->unlock();

    if (!scr->dsa_texture && scr->screen_texture) {
        const epoc::config::screen_mode &mode_info = scr->current_mode();
        const int max_square =
            eka2l1::common::max<int>(mode_info.size.x, mode_info.size.y);

        if (max_square > 0) {
            scr->dsa_texture = eka2l1::drivers::create_bitmap(st.graphics_driver.get(),
                eka2l1::vec2(max_square, max_square), 32);

            static bool logged_dsa = false;
            if (!logged_dsa) {
                logged_dsa = true;
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] dsa_texture created handle=0x%llx (max_square=%d)\n",
                    static_cast<unsigned long long>(scr->dsa_texture), max_square);
            }
        }
    }

    // Notify only after redraw + dsa create so retro_run does not upload/composite early.
    notify_os_display_pass_complete();
}

} // namespace eka2l1::libretro
