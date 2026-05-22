// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <drivers/graphics/emu_window.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace eka2l1::libretro {

// A minimal emu_window that the libretro core drives instead of SDL2. It owns
// no native handle; the GL context comes from the libretro HW render
// callback, and input events are pushed in from `poll_input()`.
class libretro_emu_window final : public eka2l1::drivers::emu_window {
public:
    explicit libretro_emu_window(std::uint32_t w, std::uint32_t h);
    ~libretro_emu_window() override = default;

    void init(std::string title, eka2l1::vec2 size, std::uint32_t flags) override;

    void poll_events() override {}
    void shutdown() override {}
    void set_fullscreen(bool /*fullscreen*/) override {}

    bool should_quit() override { return quit_.load(std::memory_order_acquire); }

    void change_title(std::string /*title*/) override {}

    eka2l1::vec2 window_size() override     { return {(int)width_, (int)height_}; }
    eka2l1::vec2 window_fb_size() override  { return {(int)width_, (int)height_}; }
    eka2l1::vec2d get_mouse_pos() override  { return {0.0, 0.0}; }

    bool get_mouse_button_hold(int /*mouse_btt*/) override { return false; }

    void set_userdata(void *u) override { userdata_ = u; }
    void *get_userdata() override        { return userdata_; }

    bool set_cursor(eka2l1::drivers::cursor */*cur*/) override { return true; }
    void cursor_visiblity(bool /*v*/) override {}
    bool cursor_visiblity() override { return false; }

    // Called from `retro_run` when the frontend reports a new framebuffer
    // size (e.g. user changed RetroArch's video resolution).
    void resize(std::uint32_t w, std::uint32_t h);

    void request_quit() { quit_.store(true, std::memory_order_release); }

    std::uint32_t width()  const { return width_; }
    std::uint32_t height() const { return height_; }

private:
    std::uint32_t width_;
    std::uint32_t height_;
    void *userdata_ = nullptr;
    std::atomic<bool> quit_{false};
};

} // namespace eka2l1::libretro
