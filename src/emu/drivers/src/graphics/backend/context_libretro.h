/*
 *
 * Minimal GL context for libretro: the frontend owns the GLES context.
 */
#pragma once

#include <drivers/graphics/context.h>

namespace eka2l1::drivers::graphics {

class gl_context_libretro final : public gl_context {
public:
    gl_context_libretro();

    bool make_current() override;
    bool clear_current() override;
    void swap_buffers() override;
    void update(std::uint32_t new_width, std::uint32_t new_height) override;
    void set_swap_interval(std::int32_t interval) override;
    bool is_headless() const override;
    std::unique_ptr<gl_context> create_shared_context() override;
};

} // namespace eka2l1::drivers::graphics
