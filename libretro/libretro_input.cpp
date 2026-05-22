// SPDX-License-Identifier: GPL-3.0-or-later
//
// RetroPad <-> Symbian key bridge.
//
// Android EKA2L1 injects host keys via `key_raw` + Symbian std_scan_code values
// (see Keycode.java). We mirror that path instead of Qt's `key` + keycode.inc
// mapping, which rejects unmapped codes in make_key_event().

#include "libretro_input.h"
#include "libretro_internal.h"

#include <drivers/input/common.h>
#include <kernel/kernel.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <array>
#include <atomic>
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
    auto *winserv = get_winserv(st);
    if (!winserv) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] setup_input_bridge: window server not available\n");
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] input bridge wired to WServ\n");
}

void poll_input() {
    if (!input_poll_cb) {
        return;
    }
    input_poll_cb();

    auto &st = state();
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
}

} // namespace eka2l1::libretro
