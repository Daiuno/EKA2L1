// SPDX-License-Identifier: GPL-3.0-or-later
// Placeholder TU so the libretro build's CMakeLists.txt has a 1:1 mapping
// with the standalone build (`emu_controller_sdl2.cpp` -> backend dir). The
// real controller bridging happens inside the libretro/ target.
namespace eka2l1::drivers::libretro_stub {
inline void anchor() {}
}
