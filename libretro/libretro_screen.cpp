// SPDX-License-Identifier: GPL-3.0-or-later
//
// Screen compositing for the libretro core.
//
// EKA2L1's window server has two paths into the visible screen:
//
//   * WServ-driven redraws — `scr->redraw(driver)` walks the window tree
//     and queues GL commands. Triggered automatically by Symbian's
//     animation_scheduler from inside `symsys->loop()` (which runs on our
//     OS thread). The libretro main thread pumps the resulting commands
//     in `render_frame()`.
//
//   * Direct Screen Access (DSA) — apps blit directly into a CPU-side
//     "screen buffer chunk". Many N-Gage and pre-S60 games use this
//     exclusively; WServ never sees the pixels. We snapshot the chunk
//     once per frame, upload it into `dsa_texture`, and blit dsa_texture
//     onto `screen_texture` so the composite path below stays uniform.
//
// The previous revision did three expensive things every single frame:
// take *two* full-resolution snapshots (once for upload, again inside
// `present_screen_to_swapchain`), allocate fresh vectors each time, and
// run a byte-by-byte BGRA→RGBA loop on each copy. With a 360×640×4 buffer
// that's roughly 7 MB of memcpy per frame — 2–4 ms on an A-series CPU,
// charged against the 16.67 ms 60 FPS budget. The new code keeps a single
// reusable buffer, copies the CPU chunk verbatim (channel mapping is done
// via GPU swizzle), and returns early when the snapshot hash is unchanged.

#include "libretro_screen.h"
#include "libretro_emu_window.h" // libretro_emu_window: width()/height()/resize() used here
#include "libretro_internal.h"

#include <libretro.h>

#include <common/algorithm.h>
#include <config/config.h>
#include <drivers/graphics/graphics.h>
#include <drivers/itc.h>
#include <kernel/kernel.h>
#include <services/window/common.h>
#include <services/window/screen.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace eka2l1::libretro {

namespace {

struct screen_callback_entry {
    epoc::screen *screen = nullptr;
    std::size_t   handle = 0;
};

std::vector<screen_callback_entry> g_screen_callbacks;
std::atomic<std::uint64_t>         g_present_callback_count{0};
// Set when Symbian fires a Direct Screen Access present (UpdateScreen path).
// WServ-only titles never set this; uploading their idle CPU chunk was the
// source of the blue/orange channel flicker after the performance refactor.
std::atomic<bool>                  g_dsa_upload_pending{false};
std::atomic<bool>                  g_game_uses_dsa{false};

// One-shot reusable snapshot. The libretro main thread is the sole user;
// the OS thread never touches this state. Sized lazily on first use.
struct cpu_snapshot_state {
    std::vector<std::uint8_t> pixels;        // raw CPU chunk copy (BGRX layout)
    eka2l1::vec2              screen_size{0, 0};
    epoc::display_mode        disp_mode = epoc::display_mode::color16m;
    float                     rotation_draw = 0.0f;
    eka2l1::rect              source_rect{{0, 0}, {0, 0}};
    eka2l1::rect              dest_rect{{0, 0}, {0, 0}};
    bool                      valid = false;

    // FNV-1a of the most recently *uploaded* payload. Sampled on a sparse
    // stride for speed; spurious matches are harmless.
    std::uint64_t last_uploaded_hash = 0;

    // Marker that lets us re-upload once after a size change even if the
    // hash happens to match (bytes might collide across resolutions).
    eka2l1::vec2 last_size{0, 0};
};

cpu_snapshot_state &snapshot_state() {
    static cpu_snapshot_state inst;
    return inst;
}

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime  = 1099511628211ULL;

// Copy the Symbian CPU screen chunk verbatim. Channel mapping is handled
// by the GPU swizzle in append_cpu_blit_to_screen_texture — matching
// dispatch/screen.cpp. Manual BGR→RGB swapping here was wrong and caused
// blue/orange flicker against the WServ GL path.
bool snapshot_into(epoc::screen *scr, cpu_snapshot_state &out, std::uint64_t &hash_out) {
    hash_out = 0;
    if (!scr || !scr->screen_buffer_chunk) {
        return false;
    }

    const epoc::config::screen_mode &mode_info = scr->current_mode();
    const eka2l1::vec2 screen_size = mode_info.size;
    if (screen_size.x <= 0 || screen_size.y <= 0) {
        return false;
    }

    // Single non-blocking attempt: if Symbian is mid-redraw on the OS
    // thread we just ship the previous frame. Spinning here used to
    // burn up to 25 ms.
    std::unique_lock<std::mutex> buffer_guard(scr->screen_mutex, std::try_to_lock);
    if (!buffer_guard.owns_lock()) {
        return false;
    }

    if (!scr->screen_buffer_chunk) {
        return false;
    }

    const std::size_t pixels   = static_cast<std::size_t>(screen_size.x) *
                                 static_cast<std::size_t>(screen_size.y);
    const std::size_t bytes    = pixels * 4U;
    const std::uint8_t *src_px = scr->screen_buffer_ptr();
    if (!src_px) {
        return false;
    }

    if (out.pixels.size() != bytes) {
        out.pixels.resize(bytes);
    }
    std::memcpy(out.pixels.data(), src_px, bytes);

    std::uint64_t hash = kFnvOffset;
    constexpr std::size_t kHashStride = 257U;
    for (std::size_t i = 0; i < bytes; i += kHashStride) {
        hash ^= out.pixels[i];
        hash *= kFnvPrime;
    }

    out.screen_size  = screen_size;
    out.disp_mode    = scr->disp_mode;
    out.rotation_draw =
        ((mode_info.rotation == 90) || (mode_info.rotation == 180)) ? 180.0f : 0.0f;
    out.source_rect  = eka2l1::rect{{0, 0}, screen_size};
    out.dest_rect    = out.source_rect;
    if (out.rotation_draw != 0.0f) {
        out.dest_rect.top = out.dest_rect.size;
    }
    out.dest_rect.scale(scr->display_scale_factor);
    out.valid = true;
    hash_out = hash;
    return true;
}

void append_cpu_blit_to_screen_texture(eka2l1::drivers::graphics_command_builder &builder,
    epoc::screen *scr, const cpu_snapshot_state &cpu) {
    if (!cpu.valid || !scr->dsa_texture) {
        return;
    }

    builder.update_bitmap(scr->dsa_texture,
        reinterpret_cast<const char *>(cpu.pixels.data()),
        cpu.pixels.size(),
        {0, 0}, cpu.screen_size,
        static_cast<std::size_t>(cpu.screen_size.x));

    // Match dispatch/screen.cpp: BGRX buffers need alpha forced to 1 via
    // swizzle, not a CPU-side channel swap.
    switch (scr->disp_mode) {
        case epoc::display_mode::color16m:
        case epoc::display_mode::color16mu:
        case epoc::display_mode::color16ma:
            builder.set_swizzle(scr->dsa_texture,
                eka2l1::drivers::channel_swizzle::red,
                eka2l1::drivers::channel_swizzle::green,
                eka2l1::drivers::channel_swizzle::blue,
                eka2l1::drivers::channel_swizzle::one);
            break;
        default:
            break;
    }

    auto &st = state();
    const auto filter = (st.config && st.config->nearest_neighbor_filtering)
        ? eka2l1::drivers::filter_option::nearest
        : eka2l1::drivers::filter_option::linear;

    builder.set_feature(eka2l1::drivers::graphics_feature::clipping, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::blend, false);
    builder.set_texture_filter(scr->dsa_texture, true, filter);
    builder.set_texture_filter(scr->dsa_texture, false, filter);

    builder.bind_bitmap(scr->screen_texture);
    builder.draw_bitmap(scr->dsa_texture, 0, cpu.dest_rect, cpu.source_rect,
        eka2l1::vec2(0, 0), cpu.rotation_draw, 0);
    builder.bind_bitmap(0);
}

void on_screen_redraw(void * /*userdata*/, epoc::screen * /*scr*/, bool is_dsa) {
    if (is_dsa) {
        g_game_uses_dsa.store(true, std::memory_order_release);
        g_dsa_upload_pending.store(true, std::memory_order_release);
    }
    g_present_callback_count.fetch_add(1, std::memory_order_relaxed);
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

// Called from the main thread with `g_libretro_immediate_gl_submit=true`,
// so `create_bitmap` (a sync command) dispatches inline rather than
// round-tripping through the GL queue. Safe to call every frame: it's a
// no-op once the texture exists.
void ensure_dsa_texture_inline(core_state &st, epoc::screen *scr) {
    if (!scr || scr->dsa_texture || !scr->screen_texture) {
        return;
    }

    const epoc::config::screen_mode &mode_info = scr->current_mode();
    const int max_square = eka2l1::common::max<int>(mode_info.size.x, mode_info.size.y);
    if (max_square <= 0) {
        return;
    }

    scr->dsa_texture = eka2l1::drivers::create_bitmap(st.graphics_driver.get(),
        eka2l1::vec2(max_square, max_square), 32);

    static bool logged = false;
    if (!logged) {
        logged = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] dsa_texture created handle=0x%llx (max_square=%d)\n",
            static_cast<unsigned long long>(scr->dsa_texture), max_square);
    }
}

// First-frame bootstrap: WServ won't have created `screen_texture` yet
// (no app has scheduled a redraw); kick one off directly so the very
// first composite has something to draw. After this the
// animation_scheduler does the work.
void ensure_screen_texture_inline(core_state &st, epoc::screen *scr) {
    if (!scr || scr->screen_texture) {
        return;
    }

    auto *kern = st.symsys ? st.symsys->get_kernel_system() : nullptr;
    if (!kern) {
        return;
    }

    kern->lock();
    {
        const std::lock_guard<std::mutex> guard(scr->screen_mutex);
        scr->redraw(st.graphics_driver.get());
    }
    kern->unlock();

    static bool logged = false;
    if (!logged) {
        logged = true;
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] initial scr->redraw bootstrap (screen_texture=0x%llx)\n",
            static_cast<unsigned long long>(scr->screen_texture));
    }
}

} // namespace

void unregister_screen_present_callbacks() {
    for (const auto &entry : g_screen_callbacks) {
        if (entry.screen) {
            entry.screen->remove_screen_redraw_callback(entry.handle);
        }
    }
    g_screen_callbacks.clear();
    g_dsa_upload_pending.store(false, std::memory_order_release);
    g_game_uses_dsa.store(false, std::memory_order_release);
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
    geom.max_width   = st.fb_width;
    geom.max_height  = st.fb_height;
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

void upload_cpu_screen_buffer_to_gpu() {
    auto &st = state();
    if (!st.symsys || !st.graphics_driver || !st.gl_ready) {
        return;
    }

    auto *kern = st.symsys->get_kernel_system();
    epoc::screen *scr = get_display_screen(kern);
    if (!scr) {
        return;
    }

    // Bootstrap: ensure screen_texture exists. WServ creates it via
    // `set_screen_mode` on first redraw; until that happens we have
    // nothing to composite. One shot is enough — animation_scheduler
    // takes over after the first window appears.
    ensure_screen_texture_inline(st, scr);

    if (!scr->screen_buffer_chunk || !scr->screen_texture) {
        return;
    }

    // WServ-only apps never write the CPU chunk for display. Uploading it
    // on top of the GL-rendered screen_texture caused R/B channel corruption
    // (blue ↔ orange flicker) whenever our sparse hash differed from stale
    // chunk bytes.
    if (!g_game_uses_dsa.load(std::memory_order_acquire)) {
        return;
    }

    if (!g_dsa_upload_pending.exchange(false, std::memory_order_acq_rel)) {
        EKA2L1_LR_TRACE("upload_cpu_screen: skip (no DSA present pending)");
        return;
    }

    // dsa_texture used to be created on the OS thread, which forced a
    // synchronous wait every frame at startup. We create it here on the
    // main thread (with immediate-submit on) so it's a single inline
    // dispatch, then never again.
    ensure_dsa_texture_inline(st, scr);
    if (!scr->dsa_texture) {
        return;
    }

    cpu_snapshot_state &snap = snapshot_state();
    std::uint64_t fresh_hash = 0;
    if (!snapshot_into(scr, snap, fresh_hash)) {
        // Mutex contended or chunk missing — leave the GPU showing the
        // previous frame. This used to retry for 25 ms; that's gone.
        return;
    }

    const bool size_changed = (snap.last_size.x != snap.screen_size.x) ||
                              (snap.last_size.y != snap.screen_size.y);
    if (!size_changed && fresh_hash == snap.last_uploaded_hash) {
        // Nothing new to push. Most static frames hit this path —
        // saving an `update_bitmap` (which copies the whole RGBA buffer
        // a third time inside the driver), a `draw_bitmap`, and the
        // command list submit overhead.
        EKA2L1_LR_TRACE("upload_cpu_screen: skip (unchanged)");
        return;
    }

    eka2l1::drivers::graphics_command_builder builder;
    append_cpu_blit_to_screen_texture(builder, scr, snap);

    eka2l1::drivers::command_list list = builder.retrieve_command_list();
    if (list.size_ > 0) {
        st.graphics_driver->submit_command_list(list);
    }

    snap.last_uploaded_hash = fresh_hash;
    snap.last_size          = snap.screen_size;

    static std::uint64_t upload_serial = 0;
    ++upload_serial;
    if (upload_serial <= 5 || (upload_serial % 600) == 0) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] cpu screen upload #%llu: hash=0x%llx size=%dx%d present_cb=%llu\n",
            static_cast<unsigned long long>(upload_serial),
            static_cast<unsigned long long>(fresh_hash),
            snap.screen_size.x, snap.screen_size.y,
            static_cast<unsigned long long>(present_callback_count()));
    }
}

void wait_for_dsa_texture_ready() {
    // No-op: dsa_texture is now created inline on the main thread by
    // `upload_cpu_screen_buffer_to_gpu`. Kept for ABI compatibility with
    // any caller still expecting the symbol.
}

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
    if (!scr->screen_texture) {
        // Still warming up — the bootstrap inside upload_cpu_screen runs
        // first thing in `render_frame`, but on the very first frame
        // before any app has spawned a window we can land here.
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

    scr->set_native_scale_factor(st.graphics_driver.get(), 1.0f, 1.0f);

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
            "[eka2l1-lr] composite: screen_texture draw_bitmap to HW FBO %ux%u (screen %dx%d)\n",
            win_w, win_h, scr_size.x, scr_size.y);
    }
}

void drive_display_frame_on_os_thread() {
    // Deprecated. Symbian's animation_scheduler runs `scr->redraw` from
    // inside `symsys->loop()` on the OS thread; the libretro main thread
    // just pumps the resulting GL queue inside `render_frame()`. Forcing
    // an extra redraw here used to cost us a per-frame kernel + screen
    // mutex round-trip that serialised CPU emulation against the
    // libretro video pipeline.
}

} // namespace eka2l1::libretro
