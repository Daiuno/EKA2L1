// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace eka2l1::libretro {

// Poll RETRO_ENVIRONMENT_GET_THROTTLE_STATE for pause and refresh the run heartbeat.
// Must only be called from retro_run().
void sync_throttle_from_runloop();

// Refresh the run heartbeat without re-querying throttle (retro_run tail).
void touch_run_heartbeat();

void reset_emulation_throttle();

bool emulation_is_paused();

} // namespace eka2l1::libretro
