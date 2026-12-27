// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <libretro.h>

namespace eka2l1::libretro {

struct core_state;

// Populate the descriptor table the frontend uses to render the controller
// overlay (joypad layout / button labels).
void set_input_descriptors();

// Pumped once per `retro_run`. Polls RetroPad + RetroKeyboard +
// RETRO_DEVICE_POINTER and injects Symbian key/touch events into WServ
// (same paths as Android).
void poll_input();

// Dispatch queued events only on the Symbian OS thread.
void dispatch_pending_input(core_state &st);

// Log WServ readiness after stage_two completes.
void setup_input_bridge(core_state &st);

} // namespace eka2l1::libretro
