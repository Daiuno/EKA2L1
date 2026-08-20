// SPDX-License-Identifier: GPL-3.0-or-later
//
// Screen compositing for the libretro core.
//
// Symbian draws into `screen_texture` via queued GL commands:
//   * WServ animation_scheduler → scr->redraw()
//   * dispatch UpdateScreen / flexible_post → update_bitmap + draw_bitmap
//
// Those commands are produced inside symsys->loop() and drained on the
// libretro main thread in render_frame(). BGRX→RGBA conversion for 32 bpp
// CPU uploads lives in shared_graphics_driver::update_bitmap (libretro).

#include "libretro_screen.h"
#include "libretro_emu_window.h"
#include "libretro_internal.h"

#include <libretro.h>

#include <config/config.h>
#include <drivers/graphics/graphics.h>
#include <kernel/kernel.h>
#include <services/window/screen.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <algorithm>
#include <atomic>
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
std::atomic<std::uint64_t>         g_present_callback_count{0};

void on_screen_redraw(void * /*userdata*/, epoc::screen * /*scr*/, bool /*is_dsa*/) {
    g_present_callback_count.fetch_add(1, std::memory_order_relaxed);
}

// Integer WServ scale: vector fonts re-rasterize at this size. 2x is the
// visual/fill-rate balance (N-Gage 240x320 → 480x640). Raise only if glyphs
// still look like 240p bitmaps.
int ui_integer_scale(const int width, const int height) {
    if (width <= 0 || height <= 0) {
        return 1;
    }

    int scale = 2;

    while (scale > 1
        && (width * scale > static_cast<int>(kMaxFbWidth)
            || height * scale > static_cast<int>(kMaxFbHeight))) {
        --scale;
    }

    return scale;
}

void apply_ui_output_scale(core_state &st, epoc::screen *scr, const bool publish_geometry) {
    if (!scr) {
        return;
    }

    const auto &mode = scr->current_mode();
    const int scale = ui_integer_scale(mode.size.x, mode.size.y);
    const std::uint32_t out_w = static_cast<std::uint32_t>(mode.size.x * scale);
    const std::uint32_t out_h = static_cast<std::uint32_t>(mode.size.y * scale);

    const bool size_changed = (st.fb_width != out_w) || (st.fb_height != out_h);
    st.fb_width = out_w;
    st.fb_height = out_h;

    if (st.window) {
        st.window->resize(st.fb_width, st.fb_height);
    }

    if (st.graphics_driver) {
        const float scale_f = static_cast<float>(scale);
        scr->set_native_scale_factor(st.graphics_driver.get(), scale_f, scale_f);
    }

    if (publish_geometry && size_changed) {
        publish_video_geometry_to_frontend();
    }
}

epoc::screen *get_display_screen(eka2l1::kernel_system *kern) {
    if (!kern) {
        return nullptr;
    }
    auto *winserv = reinterpret_cast<window_server *>(
        kern->get_by_name<service::server>(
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

void ensure_screen_texture_inline(core_state &st, epoc::screen *scr) {
    if (!scr || scr->screen_texture) {
        return;
    }

    if (!st.symsys || !st.graphics_driver) {
        return;
    }

    // OS-thread WServ holds screen_mutex while blocked in sync create_bitmap.
    // Blocking on that mutex without pumping deadlocks the waiter. Pump until
    // the lock is free, then redraw (create_bitmap inlines on this thread).
    while (!scr->screen_mutex.try_lock()) {
        if (pump_all_pending_graphics(st) == 0) {
            std::this_thread::yield();
        }
    }

    {
        const std::lock_guard<std::mutex> guard(scr->screen_mutex, std::adopt_lock);
        if (!scr->screen_texture) {
            scr->redraw(st.graphics_driver.get());
        }
    }

    static bool logged = false;
    if (!logged) {
        logged = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] initial scr->redraw bootstrap (screen_texture=0x%llx)\n",
            static_cast<unsigned long long>(scr->screen_texture));
    }
}

} // namespace

void deinit_all_epoc_screen_graphics(core_state &st) {
    if (!st.symsys || !st.graphics_driver) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return;
    }

    auto *winserv = reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(st.symsys->get_symbian_version_use())));
    if (!winserv) {
        return;
    }

    for (epoc::screen *scr = winserv->get_screens(); scr; scr = scr->next) {
        scr->deinit(st.graphics_driver.get());
        scr->screen_texture = 0;
        scr->dsa_texture    = 0;
    }
}

void reset_libretro_screen_session_state(core_state &st) {
    unregister_screen_present_callbacks();
    g_present_callback_count.store(0, std::memory_order_relaxed);
    st.fb_width  = 640;
    st.fb_height = 480;
    st.first_frame = true;
}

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
            apply_ui_output_scale(st, scr, false);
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
    geom.max_width   = kMaxFbWidth;
    geom.max_height  = kMaxFbHeight;
    geom.aspect_ratio =
        static_cast<float>(st.fb_width) / static_cast<float>(st.fb_height);

    if (env_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geom)) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] SET_GEOMETRY %ux%u (max %ux%u)\n",
            st.fb_width, st.fb_height, kMaxFbWidth, kMaxFbHeight);
    }
}

std::uint64_t present_callback_count() {
    return g_present_callback_count.load(std::memory_order_relaxed);
}

void upload_cpu_screen_buffer_to_gpu() {
    // Deprecated: dispatch UpdateScreen queues GL commands during loop();
    // render_frame() pumps them. Kept for ABI compatibility.
}

void wait_for_dsa_texture_ready() {}

void composite_screen_to_hw_fbo() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    epoc::screen *scr = get_display_screen(kern);
    if (!scr) {
        return;
    }

    apply_ui_output_scale(st, scr, true);
    ensure_screen_texture_inline(st, scr);

    if (!scr->screen_texture) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] composite: waiting for screen_texture\n");
        }
        return;
    }

    auto &crr_mode = scr->current_mode();
    eka2l1::vec2 scr_size = crr_mode.size;
    if (scr_size.x <= 0 || scr_size.y <= 0) {
        return;
    }

    const std::uint32_t win_w = st.window ? st.window->width()  : st.fb_width;
    const std::uint32_t win_h = st.window ? st.window->height() : st.fb_height;
    if (win_w == 0 || win_h == 0) {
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

    eka2l1::rect src{{0, 0}, scr_size};
    eka2l1::rect dest{{0, 0}, swapchain_size};

    if (scr->ui_rotation % 180 != 0) {
        std::swap(dest.size.x, dest.size.y);
        std::swap(src.size.x,  src.size.y);
    }

    src.size.x = static_cast<int>(src.size.x * scr->display_scale_factor);
    src.size.y = static_cast<int>(src.size.y * scr->display_scale_factor);

    const auto filter = (st.config && st.config->nearest_neighbor_filtering)
        ? eka2l1::drivers::filter_option::nearest
        : eka2l1::drivers::filter_option::linear;

    builder.set_texture_filter(scr->screen_texture, true,  filter);
    builder.set_texture_filter(scr->screen_texture, false, filter);
    builder.draw_bitmap(scr->screen_texture, 0, dest, src, eka2l1::vec2(0, 0),
        static_cast<float>(scr->ui_rotation), 0);

    builder.present(nullptr);
    eka2l1::drivers::command_list list = builder.retrieve_command_list();
    if (list.size_ > 0) {
        st.graphics_driver->submit_command_list(list);
    }

    static bool logged = false;
    if (!logged) {
        logged = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] composite: screen_texture draw_bitmap to HW FBO %ux%u (screen %dx%d scale=%.2f)\n",
            win_w, win_h, scr_size.x, scr_size.y,
            static_cast<double>(scr->display_scale_factor));
    }
}

void drive_display_frame_on_os_thread() {}

} // namespace eka2l1::libretro
