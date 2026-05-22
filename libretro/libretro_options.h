// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace eka2l1::libretro {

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
};

option_values &options();

} // namespace eka2l1::libretro
