// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::libretro {

struct core_state;

// Start/stop the dedicated Symbian OS thread (continuous symsys->loop).
void start_os_thread();
void stop_os_thread();
bool os_thread_is_running();

} // namespace eka2l1::libretro
