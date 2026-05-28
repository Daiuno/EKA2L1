// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace eka2l1 {
class system;
}

namespace eka2l1::libretro {

void register_screen_present_callbacks(eka2l1::system *sys);
void unregister_screen_present_callbacks();

struct core_state;

/** Destroy all epoc::screen GPU bitmaps while the graphics driver is live. */
void deinit_all_epoc_screen_graphics(core_state &st);

/** Clear screen callbacks and reset default video geometry for a new session. */
void reset_libretro_screen_session_state(core_state &st);

/** Symbian redraw on the OS thread (after symsys->loop). Do not call from retro_run. */
void drive_display_frame_on_os_thread();

/** Upload CPU screen buffer to GPU (main thread; mirrors WServ UpdateScreen). */
void upload_cpu_screen_buffer_to_gpu();

/** Composite the Symbian screen texture into the libretro HW FBO (main thread). */
void composite_screen_to_hw_fbo();

/** Pump until OS thread finishes creating dsa_texture (or timeout). */
void wait_for_dsa_texture_ready();

/** Notify the frontend of the current base/max render size. */
void publish_video_geometry_to_frontend();

std::uint64_t present_callback_count();

} // namespace eka2l1::libretro
