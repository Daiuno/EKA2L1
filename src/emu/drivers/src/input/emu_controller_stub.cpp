// SPDX-License-Identifier: GPL-3.0-or-later
// libretro replacement for emu_controller.cpp.
//
// The standalone EKA2L1 builds use SDL2's GameController API to poll physical
// controllers (`emu_controller_sdl2`). RetroArch already polls hardware on our
// behalf and surfaces button state through `retro_input_state_t`, so the
// libretro core never needs a polling backend. We still need to provide the
// `new_emu_controller` factory because other parts of the codebase call into
// it via the standard `controller_type::sdl2` enum value.

#include <drivers/input/emu_controller.h>

namespace eka2l1::drivers {

class emu_controller_stub final : public emu_controller {
public:
    void start_polling() override {}
    void stop_polling() override {}
};

emu_controller_ptr new_emu_controller(controller_type /*ctl_type*/) {
    return std::make_unique<emu_controller_stub>();
}

} // namespace eka2l1::drivers
