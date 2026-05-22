// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace eka2l1::libretro {

// Sets up the libretro HW render callback for OpenGL ES 3.0 (the API EKA2L1
// uses on iOS / Android). Must be called from `retro_load_game` after the
// environment callback has been set.
bool init_hw_render();

// Run by RetroArch right after the GL context becomes current. Forwarded
// straight to graphics driver creation.
void on_context_reset();

// Run by RetroArch when the context is about to be destroyed.
void on_context_destroy();

// Drain pending GL command lists on the main thread, then video_cb.
void render_frame();

} // namespace eka2l1::libretro
