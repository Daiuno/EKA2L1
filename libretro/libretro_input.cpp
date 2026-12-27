// SPDX-License-Identifier: GPL-3.0-or-later
//
// RetroPad + RetroKeyboard + RETRO_DEVICE_POINTER <-> Symbian input bridge.
//
// Android EKA2L1 injects host keys via `key_raw` + Symbian std_scan_code values
// (see Keycode.java) and touch via `input_event_type::touch` (see thread.cpp
// touch_screen). We mirror both paths instead of Qt's `key` + keycode.inc
// mapping, which rejects unmapped codes in make_key_event().
//
// Joypad and keyboard are polled every frame and OR-merged per scancode so a
// pad button and its overlapping digit (L1/* , L2/2, …) can be held together.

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
#include <cmath>
#include <mutex>
#include <vector>
#include <cstdint>

namespace eka2l1::libretro {

namespace {

constexpr std::uint32_t SC_UP     = epoc::std_key_up_arrow;
constexpr std::uint32_t SC_DOWN   = epoc::std_key_down_arrow;
constexpr std::uint32_t SC_LEFT   = epoc::std_key_left_arrow;
constexpr std::uint32_t SC_RIGHT  = epoc::std_key_right_arrow;
constexpr std::uint32_t SC_FIRE   = epoc::std_key_device_3;       // centre / Fire
constexpr std::uint32_t SC_GREEN  = epoc::std_key_application_0;  // call
constexpr std::uint32_t SC_RED    = epoc::std_key_application_1;  // end-call
constexpr std::uint32_t SC_MENU   = epoc::std_key_menu;
constexpr std::uint32_t SC_SOFT_L = epoc::std_key_device_0;
constexpr std::uint32_t SC_SOFT_R = epoc::std_key_device_1;
constexpr std::uint32_t SC_STAR   = static_cast<std::uint32_t>('*');
constexpr std::uint32_t SC_HASH   = epoc::std_key_hash;
constexpr std::uint32_t SC_0      = static_cast<std::uint32_t>('0');
constexpr std::uint32_t SC_1      = static_cast<std::uint32_t>('1');
constexpr std::uint32_t SC_2      = static_cast<std::uint32_t>('2');
constexpr std::uint32_t SC_3      = static_cast<std::uint32_t>('3');
constexpr std::uint32_t SC_4      = static_cast<std::uint32_t>('4');
constexpr std::uint32_t SC_5      = static_cast<std::uint32_t>('5');
constexpr std::uint32_t SC_6      = static_cast<std::uint32_t>('6');
constexpr std::uint32_t SC_7      = static_cast<std::uint32_t>('7');
constexpr std::uint32_t SC_8      = static_cast<std::uint32_t>('8');
constexpr std::uint32_t SC_9      = static_cast<std::uint32_t>('9');

struct source_map {
    unsigned device;
    unsigned id;
    std::uint32_t scancode;
};

// RetroPad and RetroKeyboard both feed the same scancodes. Overlaps (L1/* ,
// R1/#, L2/2, R2/8, L3/4, R3/6) are OR-merged in poll_mapped_keys().
constexpr source_map k_sources[] = {
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_UP,     SC_UP},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_DOWN,   SC_DOWN},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_LEFT,   SC_LEFT},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_RIGHT,  SC_RIGHT},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_START,  SC_GREEN},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_SELECT, SC_RED},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_A,      SC_FIRE},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_B,      SC_MENU},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_X,      SC_SOFT_L},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_Y,      SC_SOFT_R},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_L,      SC_STAR},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_R,      SC_HASH},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_L2,     SC_2},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_R2,     SC_8},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_L3,     SC_4},
    {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_ID_JOYPAD_R3,     SC_6},

    {RETRO_DEVICE_KEYBOARD, RETROK_0, SC_0},
    {RETRO_DEVICE_KEYBOARD, RETROK_1, SC_1},
    {RETRO_DEVICE_KEYBOARD, RETROK_2, SC_2},
    {RETRO_DEVICE_KEYBOARD, RETROK_3, SC_3},
    {RETRO_DEVICE_KEYBOARD, RETROK_4, SC_4},
    {RETRO_DEVICE_KEYBOARD, RETROK_5, SC_5},
    {RETRO_DEVICE_KEYBOARD, RETROK_6, SC_6},
    {RETRO_DEVICE_KEYBOARD, RETROK_7, SC_7},
    {RETRO_DEVICE_KEYBOARD, RETROK_8, SC_8},
    {RETRO_DEVICE_KEYBOARD, RETROK_9, SC_9},
    {RETRO_DEVICE_KEYBOARD, RETROK_ASTERISK, SC_STAR},
    {RETRO_DEVICE_KEYBOARD, RETROK_HASH,     SC_HASH},
    // Numpad aliases so a hardware keypad still hits 0-9 / *.
    {RETRO_DEVICE_KEYBOARD, RETROK_KP0, SC_0},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP1, SC_1},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP2, SC_2},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP3, SC_3},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP4, SC_4},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP5, SC_5},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP6, SC_6},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP7, SC_7},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP8, SC_8},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP9, SC_9},
    {RETRO_DEVICE_KEYBOARD, RETROK_KP_MULTIPLY, SC_STAR},
};

struct tracked_key {
    std::uint32_t scancode;
    bool last = false;
};

constexpr std::size_t kTrackedCount = 22;

std::array<tracked_key, kTrackedCount> g_tracked{{
    {SC_UP}, {SC_DOWN}, {SC_LEFT}, {SC_RIGHT},
    {SC_GREEN}, {SC_RED}, {SC_FIRE}, {SC_MENU}, {SC_SOFT_L}, {SC_SOFT_R},
    {SC_STAR}, {SC_HASH},
    {SC_0}, {SC_1}, {SC_2}, {SC_3}, {SC_4},
    {SC_5}, {SC_6}, {SC_7}, {SC_8}, {SC_9},
}};

std::atomic<bool> logged_first_key{false};
std::atomic<bool> logged_first_touch{false};

void reset_key_state() {
    for (auto &k : g_tracked) {
        k.last = false;
    }
    logged_first_key.store(false, std::memory_order_relaxed);
}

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

// WServ may take the kernel lock while the OS thread is waiting for a
// synchronous GL command. Never make the GL thread wait for that lock.
std::mutex input_mutex;
std::vector<drivers::input_event> pending_input;

void enqueue_input(const drivers::input_event &evt) {
    {
        std::lock_guard<std::mutex> lock(input_mutex);
        pending_input.push_back(evt);
    }
    state().symsys->get_kernel_system()->stop_cores_idling();
}

void queue_scancode(window_server *winserv, const std::uint32_t scancode,
    const drivers::key_state state) {
    if (!winserv) {
        return;
    }

    auto evt = make_raw_key_event(scancode, state);
    enqueue_input(evt);

    if (!logged_first_key.exchange(true, std::memory_order_relaxed)) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] first key injected: scancode=0x%X %s\n",
            scancode, state == drivers::key_state::pressed ? "down" : "up");
    }
}

int tracked_index(const std::uint32_t scancode) {
    for (std::size_t i = 0; i < g_tracked.size(); ++i) {
        if (g_tracked[i].scancode == scancode) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void poll_mapped_keys(window_server *winserv) {
    if (!input_state_cb || !winserv) {
        return;
    }

    std::array<bool, kTrackedCount> now{};
    for (const auto &src : k_sources) {
        if (input_state_cb(0, src.device, 0, src.id) == 0) {
            continue;
        }
        const int idx = tracked_index(src.scancode);
        if (idx >= 0) {
            now[static_cast<std::size_t>(idx)] = true;
        }
    }

    for (std::size_t i = 0; i < g_tracked.size(); ++i) {
        if (now[i] == g_tracked[i].last) {
            continue;
        }
        g_tracked[i].last = now[i];
        queue_scancode(winserv, g_tracked[i].scancode,
            now[i] ? drivers::key_state::pressed : drivers::key_state::released);
    }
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
    enqueue_input(evt);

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

    // Pointer is relative to the presented image (the scaled HW FBO).
    // WServ then does (pos - absolute_pos) / logic_scale_factor to get
    // guest pixels — same pairing Android uses. Mapping onto mode.size
    // here would apply the scale twice and shift every tap toward (0,0).
    scr->absolute_pos = {0, 0};

    unsigned touch_width = st.fb_width ? st.fb_width : 640u;
    unsigned touch_height = st.fb_height ? st.fb_height : 480u;
    const auto &mode = scr->current_mode();
    if (mode.size.x > 0 && mode.size.y > 0) {
        const float sx = (scr->logic_scale_factor_x > 0.0f) ? scr->logic_scale_factor_x : 1.0f;
        const float sy = (scr->logic_scale_factor_y > 0.0f) ? scr->logic_scale_factor_y : 1.0f;
        touch_width = static_cast<unsigned>(std::lround(static_cast<float>(mode.size.x) * sx));
        touch_height = static_cast<unsigned>(std::lround(static_cast<float>(mode.size.y) * sy));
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
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "Green / Call"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Red / End-Call"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "Centre / Fire"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "Menu"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,      "Left Soft-Key"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,      "Right Soft-Key"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,      "Keypad *"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,      "Keypad #"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,     "Keypad 2"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,     "Keypad 8"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,     "Keypad 4"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,     "Keypad 6"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_0,        "Keypad 0"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_1,        "Keypad 1"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_2,        "Keypad 2"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_3,        "Keypad 3"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_4,        "Keypad 4"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_5,        "Keypad 5"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_6,        "Keypad 6"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_7,        "Keypad 7"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_8,        "Keypad 8"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_9,        "Keypad 9"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_ASTERISK, "Keypad *"},
        {0, RETRO_DEVICE_KEYBOARD, 0, RETROK_HASH,     "Keypad #"},
        {0},
    };
    env_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void *)desc);
}

void dispatch_pending_input(core_state &st) {
    std::vector<drivers::input_event> events;
    {
        std::lock_guard<std::mutex> lock(input_mutex);
        if (pending_input.empty()) return;
        events.swap(pending_input);
    }
    if (auto *winserv = get_winserv(st)) {
        for (auto &evt : events) {
            winserv->queue_input_from_driver(evt);
        }
    }
}

void setup_input_bridge(core_state &st) {
    {
        std::lock_guard<std::mutex> lock(input_mutex);
        pending_input.clear();
    }
    reset_pointer_state();
    reset_key_state();

    auto *winserv = get_winserv(st);
    if (!winserv) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] setup_input_bridge: window server not available\n");
        return;
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] input bridge wired to WServ (joypad + keyboard + pointer)\n");
}

void poll_input() {
    if (!input_poll_cb) {
        return;
    }
    input_poll_cb();

    auto &st = state();

    // OS-thread sync create_bitmap waits on the main thread to pump; drain
    // here so WServ work queued during poll_input completes in this frame.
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

    poll_mapped_keys(winserv);
    poll_pointer_input(st, winserv);

    if (st.gl_ready && st.graphics_driver) {
        pump_all_pending_graphics(st);
    }
}

} // namespace eka2l1::libretro
