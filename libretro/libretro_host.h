// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::libretro {

// Libretro: run Symbian CPU + WServ redraw on the main thread (GLES is main-thread only on iOS).
void tick_symbian_on_main_thread();

// Legacy background OS thread (unused in libretro builds).
void start_os_thread();
void stop_os_thread();

/** OS thread finished drive_display (redraw submitted); main thread may pump/composite. */
void notify_os_display_pass_complete();
/** Pump GLES while waiting for the OS redraw pass; returns lists drained in wait. */
std::size_t wait_for_os_display_pass();

} // namespace eka2l1::libretro
