
#include "context_libretro.h"

namespace eka2l1::drivers::graphics {

gl_context_libretro::gl_context_libretro() {
    m_opengl_mode = mode::opengl_es;
    m_is_shared = false;
}

bool gl_context_libretro::make_current() {
    return true;
}

bool gl_context_libretro::clear_current() {
    return true;
}

void gl_context_libretro::swap_buffers() {
    // RetroArch composites the core FBO; no platform swap needed.
}

void gl_context_libretro::update(const std::uint32_t new_width, const std::uint32_t new_height) {
    m_backbuffer_width = new_width;
    m_backbuffer_height = new_height;
}

void gl_context_libretro::set_swap_interval(const std::int32_t /*interval*/) {}

bool gl_context_libretro::is_headless() const {
    return false;
}

std::unique_ptr<gl_context> gl_context_libretro::create_shared_context() {
    return nullptr;
}

} // namespace eka2l1::drivers::graphics
