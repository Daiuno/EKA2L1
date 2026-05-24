// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::libretro {

struct core_state;

// Run one libretro frame's worth of Symbian scheduler work on the calling
// thread. GL sync commands execute inline via libretro_gl_set_immediate_submit.
void run_symbian_frame(core_state &st);

// Run symsys->loop() briefly so MMF can refill PCM after audio-thread pull.
void run_symbian_audio_pump(core_state &st, int budget_ms);

// Kept for API compatibility; libretro runs Symbian on the main thread now.
void start_os_thread();
void stop_os_thread();

void notify_os_display_pass_complete();
std::size_t wait_for_os_display_pass();

} // namespace eka2l1::libretro
