// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_emu_window.h"
#include "libretro_internal.h"

namespace eka2l1::libretro {

libretro_emu_window::libretro_emu_window(std::uint32_t w, std::uint32_t h)
    : width_(w)
    , height_(h) {}

void libretro_emu_window::init(std::string /*title*/, eka2l1::vec2 size, std::uint32_t /*flags*/) {
    if (size.x > 0 && size.y > 0) {
        width_  = static_cast<std::uint32_t>(size.x);
        height_ = static_cast<std::uint32_t>(size.y);
    }
}

void libretro_emu_window::resize(std::uint32_t w, std::uint32_t h) {
    if (w == width_ && h == height_) {
        return;
    }
    width_  = w;
    height_ = h;
    if (resize_hook) {
        resize_hook(userdata_, {(int)width_, (int)height_});
    }
}

} // namespace eka2l1::libretro
