// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::libretro {

struct core_state;

void start_os_thread();
void stop_os_thread();
// Join the OS thread after abort; detach only if it does not exit in time.
// Used on guest-app crash before the frontend tears the session down.
void force_release_os_thread_immediate();
// Stop the Symbian OS loop without joining (safe from the OS thread itself).
void signal_os_thread_shutdown_async();
bool os_thread_is_running();
bool os_shutdown_requested();
void reset_os_thread_state();

} // namespace eka2l1::libretro
