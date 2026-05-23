// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::libretro {

// Libretro: Symbian CPU runs on a background OS thread; GLES is pumped on the
// libretro main thread inside render_frame(). Never call symsys->loop() on the
// main thread — sync GL commands (create_bitmap, etc.) block until the pump
// runs, which only happens after loop() returns → deadlock.
void tick_symbian_on_main_thread();

// Background OS thread running symsys->loop() continuously (dyncom + dynarmic).
void start_os_thread();
void stop_os_thread();

/** OS thread finished drive_display (redraw submitted); main thread may pump/composite. */
void notify_os_display_pass_complete();
/** Pump GLES while waiting for the OS redraw pass; returns lists drained in wait. */
std::size_t wait_for_os_display_pass();

} // namespace eka2l1::libretro
