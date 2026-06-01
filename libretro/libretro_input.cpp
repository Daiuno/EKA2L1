// SPDX-License-Identifier: GPL-3.0-or-later
//
// RetroPad / RETRO_DEVICE_POINTER <-> Symbian input bridge.
//
// Android EKA2L1 injects host keys via `key_raw` + Symbian std_scan_code values
// (see Keycode.java) and touch via `input_event_type::touch` (see thread.cpp
// touch_screen). We mirror both paths instead of Qt's `key` + keycode.inc
// mapping, which rejects unmapped codes in make_key_event().

#include "libretro_input.h"
#include "libretro_internal.h"

#include <drivers/input/common.h>
#include <kernel/kernel.h>
#include <services/window/screen.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <array>
#include <atomic>
#include <algorithm>
#include <cstdint>

namespace eka2l1::libretro {

namespace {

struct binding {
    unsigned retro_id;
    std::uint32_t scancode;
    bool last = false;
};

// Matches Android Keycode.java / VirtualKeyboard.java (press_key → key_raw).
constexpr std::uint32_t SC_UP       = epoc::std_key_up_arrow;
constexpr std::uint32_t SC_DOWN     = epoc::std_key_down_arrow;
constexpr std::uint32_t SC_LEFT     = epoc::std_key_left_arrow;
constexpr std::uint32_t SC_RIGHT    = epoc::std_key_right_arrow;
constexpr std::uint32_t SC_FIRE     = epoc::std_key_device_3;   // centre / select
constexpr std::uint32_t SC_CANCEL   = epoc::std_key_backspace;  // end-call / clear
constexpr std::uint32_t SC_SOFT_L   = epoc::std_key_device_0;
constexpr std::uint32_t SC_SOFT_R   = epoc::std_key_device_1;
constexpr std::uint32_t SC_MENU     = epoc::std_key_menu;
constexpr std::uint32_t SC_OFF      = epoc::std_key_off;        // system / back
constexpr std::uint32_t SC_STAR     = static_cast<std::uint32_t>('*');
constexpr std::uint32_t SC_HASH     = epoc::std_key_hash;
constexpr std::uint32_t SC_1        = static_cast<std::uint32_t>('1');
constexpr std::uint32_t SC_3        = static_cast<std::uint32_t>('3');

std::array<binding, 12> bindings = {{
    {RETRO_DEVICE_ID_JOYPAD_UP,     SC_UP},
    {RETRO_DEVICE_ID_JOYPAD_DOWN,   SC_DOWN},
    {RETRO_DEVICE_ID_JOYPAD_LEFT,   SC_LEFT},
    {RETRO_DEVICE_ID_JOYPAD_RIGHT,  SC_RIGHT},
    {RETRO_DEVICE_ID_JOYPAD_A,      SC_FIRE},
    {RETRO_DEVICE_ID_JOYPAD_B,      SC_CANCEL},
    {RETRO_DEVICE_ID_JOYPAD_X,      SC_SOFT_L},
    {RETRO_DEVICE_ID_JOYPAD_Y,      SC_SOFT_R},
    {RETRO_DEVICE_ID_JOYPAD_START,  SC_MENU},
    {RETRO_DEVICE_ID_JOYPAD_SELECT, SC_OFF},
    {RETRO_DEVICE_ID_JOYPAD_L,      SC_STAR},
    {RETRO_DEVICE_ID_JOYPAD_R,      SC_HASH},
}};

binding l2_binding{RETRO_DEVICE_ID_JOYPAD_L2, SC_1};
binding r2_binding{RETRO_DEVICE_ID_JOYPAD_R2, SC_3};

std::atomic<bool> logged_first_key{false};
std::atomic<bool> logged_first_touch{false};

constexpr unsigned kMaxPointers = 16;

struct pointer_slot {
    bool pressed = false;
    int  last_x  = 0;
    int  last_y  = 0;
};

std::array<pointer_slot, kMaxPointers> g_pointers{};

window_server *get_winserv(core_state &st) {
    if (!st.symsys) {
        return nullptr;
    }

    auto *kern = st.symsys->get_kernel_system();
    if (!kern) {
        return nullptr;
    }

    return reinterpret_cast<window_server *>(kern->get_by_name<service::server>(
        get_winserv_name_by_epocver(kern->get_epoc_version())));
}

drivers::input_event make_raw_key_event(const std::uint32_t scancode,
    const drivers::key_state state) {
    drivers::input_event evt{};
    evt.type_ = drivers::input_event_type::key_raw;
    evt.key_.state_ = state;
    evt.key_.code_ = static_cast<std::int32_t>(scancode);
    return evt;
}

void queue_scancode(window_server *winserv, const std::uint32_t scancode,
    const drivers::key_state state) {
    if (!winserv) {
        return;
    }

    auto evt = make_raw_key_event(scancode, state);
    winserv->queue_input_from_driver(evt);

    if (!logged_first_key.exchange(true, std::memory_order_relaxed)) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] first key injected: scancode=0x%X %s\n",
            scancode, state == drivers::key_state::pressed ? "down" : "up");
    }
}

void dispatch_edge(binding &b, window_server *winserv) {
    if (!input_state_cb || !winserv) {
        return;
    }

    const bool now = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, b.retro_id) != 0;
    if (now == b.last) {
        return;
    }

    b.last = now;
    queue_scancode(winserv, b.scancode,
        now ? drivers::key_state::pressed : drivers::key_state::released);
}

int pointer_to_pixel(const int16_t coord, const unsigned dimension) {
    if (dimension == 0) {
        return 0;
    }
    return static_cast<int>(
        (static_cast<int>(coord) + 0x7fff) / static_cast<float>(0x7fff * 2) * dimension);
}

void queue_touch(window_server *winserv, const int x, const int y, const int z,
    const drivers::mouse_action action, const unsigned pointer_id) {
    if (!winserv) {
        return;
    }

    drivers::input_event evt{};
    evt.type_ = drivers::input_event_type::touch;
    evt.mouse_.pos_x_ = x;
    evt.mouse_.pos_y_ = y;
    evt.mouse_.pos_z_ = z;
    evt.mouse_.mouse_id = pointer_id;
    evt.mouse_.button_ = drivers::mouse_button::mouse_button_left;
    evt.mouse_.action_ = action;
    evt.mouse_.raw_screen_pos_ = false;
    winserv->queue_input_from_driver(evt);

    if (!logged_first_touch.exchange(true, std::memory_order_relaxed)) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] first touch injected: ptr=%u (%d,%d) action=%d\n",
            pointer_id, x, y, static_cast<int>(action));
    }
}

void poll_pointer_input(core_state &st, window_server *winserv) {
    if (!input_state_cb || !winserv) {
        return;
    }

    epoc::screen *scr = winserv->get_current_focus_screen();
    if (!scr) {
        return;
    }

    // Libretro pointer coords are relative to the game image. Our HW path
    // composites the Symbian screen 1:1 into the core framebuffer, so keep the
    // host draw origin/scale aligned with Android's full-frame touch mapping.
    scr->absolute_pos = {0, 0};
    if (st.graphics_driver) {
        scr->set_native_scale_factor(st.graphics_driver.get(), 1.0f, 1.0f);
    }

    unsigned touch_width = st.fb_width ? st.fb_width : 640u;
    unsigned touch_height = st.fb_height ? st.fb_height : 480u;
    const auto &mode = scr->current_mode();
    if (mode.size.x > 0 && mode.size.y > 0) {
        touch_width = static_cast<unsigned>(mode.size.x);
        touch_height = static_cast<unsigned>(mode.size.y);
    }

    const unsigned active_count = std::min(
        static_cast<unsigned>(input_state_cb(0, RETRO_DEVICE_POINTER, 0,
            RETRO_DEVICE_ID_POINTER_COUNT)),
        kMaxPointers);

    // Walk every slot each frame. Do not stop at the first inactive index:
    // after a pinch both fingers may lift together and index 1 would otherwise
    // never receive its release (Symbian keeps ptr_num=1 down → zoom/drag).
    for (unsigned idx = 0; idx < kMaxPointers; ++idx) {
        auto &ps = g_pointers[idx];
        const bool was = ps.pressed;

        const bool in_active_set = idx < active_count;
        const bool now = in_active_set &&
            input_state_cb(0, RETRO_DEVICE_POINTER, idx,
                RETRO_DEVICE_ID_POINTER_PRESSED) != 0;

        int x = ps.last_x;
        int y = ps.last_y;
        if (now) {
            x = pointer_to_pixel(
                input_state_cb(0, RETRO_DEVICE_POINTER, idx, RETRO_DEVICE_ID_POINTER_X),
                touch_width);
            y = pointer_to_pixel(
                input_state_cb(0, RETRO_DEVICE_POINTER, idx, RETRO_DEVICE_ID_POINTER_Y),
                touch_height);
        }

        if (now) {
            if (!was) {
                queue_touch(winserv, x, y, 0, drivers::mouse_action_press, idx);
            } else if (x != ps.last_x || y != ps.last_y) {
                queue_touch(winserv, x, y, 0, drivers::mouse_action_repeat, idx);
            }
        } else if (was) {
            queue_touch(winserv, ps.last_x, ps.last_y, 0, drivers::mouse_action_release, idx);
        }

        ps.pressed = now;
        if (now) {
            ps.last_x = x;
            ps.last_y = y;
        }
    }
}

void reset_pointer_state() {
    for (auto &ps : g_pointers) {
        ps = pointer_slot{};
    }
    logged_first_touch.store(false, std::memory_order_relaxed);
}

} // namespace

void set_input_descriptors() {
    if (!env_cb) {
        return;
    }

    static const retro_input_descriptor desc[] = {
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "Select / Centre"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "End-Call"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,      "Left Soft-Key"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,      "Right Soft-Key"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "Menu"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Back"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,      "Keypad *"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,      "Keypad #"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,     "Keypad 1"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,     "Keypad 3"},
        {0},
    };
    env_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void *)desc);
}

void setup_input_bridge(core_state &st) {
    reset_pointer_state();

    auto *winserv = get_winserv(st);
    if (!winserv) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] setup_input_bridge: window server not available\n");
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] input bridge wired to WServ (joypad + pointer)\n");
}

void poll_input() {
    if (!input_poll_cb) {
        return;
    }
    input_poll_cb();

    auto &st = state();

    // OS-thread sync create_bitmap waits on the main thread to pump; drain
    // here so navigation during poll_input does not hit the 34ms timeout storm.
    if (st.gl_ready && st.graphics_driver) {
        pump_all_pending_graphics(st);
    }

    if (!st.stage_two_done || !st.symsys) {
        return;
    }

    auto *winserv = get_winserv(st);
    if (!winserv) {
        return;
    }

    for (auto &b : bindings) {
        dispatch_edge(b, winserv);
    }
    dispatch_edge(l2_binding, winserv);
    dispatch_edge(r2_binding, winserv);

    poll_pointer_input(st, winserv);

    if (st.gl_ready && st.graphics_driver) {
        pump_all_pending_graphics(st);
    }
}

} // namespace eka2l1::libretro
