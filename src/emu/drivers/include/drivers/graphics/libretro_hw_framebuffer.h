/*
 * Optional hook for libretro frontends to supply the HW FBO handle.
 */
#pragma once

#include <cstdint>

namespace eka2l1::drivers::libretro_hw {

using get_current_framebuffer_fn = std::uintptr_t (*)(void);

/** Set by the libretro core from retro_hw_render_callback (may be null). */
extern get_current_framebuffer_fn get_current_framebuffer;

} // namespace eka2l1::drivers::libretro_hw
