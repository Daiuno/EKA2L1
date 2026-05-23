// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace eka2l1::libretro {

struct core_state;

// Hand the core-options v2 spec to the frontend.
void set_core_options();

// Re-read current option values from the frontend; called at the start of
// every `retro_run` so changes via RetroArch's quick-menu take effect on the
// next emulated frame.
void update_options_from_frontend();

// Public option values (filled in by update_options_from_frontend).
struct option_values {
    int  cpu_backend  = 0;     // 0 = dyncom (interpreter), 1 = dynarmic JIT
    int  device_index = 0;     // index into device manager
    bool nearest_neighbour = true;
    int  scale_type   = 1;     // 0 = native, 1 = fit width, 2 = stretch
    int  scale_ratio  = 100;
    int  gravity      = 2;     // 2 = centre
    // 0 = preferred (EKA1 on, EKA2 off — matches config.yml default),
    // 1 = off, 2 = on.  Controls GPU↔CPU screen-buffer readback after redraw.
    int  screen_buffer_sync = 0;
};

option_values &options();

// Push current option_values into config + live winserv (safe to call often).
void apply_options_to_runtime(core_state &st);

} // namespace eka2l1::libretro
