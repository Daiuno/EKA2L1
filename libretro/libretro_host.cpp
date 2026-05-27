// SPDX-License-Identifier: GPL-3.0-or-later
//
// Symbian scheduler for the libretro core (Android/Qt native architecture).
//
// Threading model (matches standalone EKA2L1):
//
//   * Symbian OS thread — continuous symsys->loop(); MMF/audio producers run here.
//   * Libretro main thread — owns GLES context; drains GL command queue each frame.
//   * Audio thread — pull/mix/submit (libretro_audio.cpp).
//
// GL commands from the OS thread are queued (never immediate-submit). Sync ITC
// calls (create_bitmap, etc.) block the OS thread until retro_run pumps the
// queue on the main thread with a live GL context.

#include "libretro_host.h"
#include "libretro_engine.h"
#include "libretro_internal.h"
#include "libretro_audio.h"
#include "libretro_throttle.h"

#include <drivers/audio/libretro_stream_notify.h>

#include <common/thread.h>
#include <system/epoc.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace eka2l1::libretro {

namespace {

constexpr const char *kOsThreadName = "Symbian OS thread";

struct os_thread_state {
    std::thread       thread;
    std::atomic<bool> started{false};
    std::atomic<bool> stop_requested{false};
    unsigned          loop_counter = 0;
};

os_thread_state g_os;
bool            g_os_thread_pause_applied = false;

void os_thread_main(core_state *st) {
    eka2l1::common::set_thread_name(kOsThreadName);
    eka2l1::common::set_thread_priority(eka2l1::common::thread_priority_high);

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] %s running\n", kOsThreadName);

    bool prev_idle = false;

    while (!g_os.stop_requested.load(std::memory_order_acquire)) {
        const bool idle = emulation_is_paused();
        if (idle != prev_idle) {
            if (idle) {
                flush_libretro_audio_buffers();
            }
            prev_idle = idle;
        }

        if (idle) {
            if (!g_os_thread_pause_applied && st && st->symsys) {
                st->symsys->pause();
                g_os_thread_pause_applied = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        if (g_os_thread_pause_applied && st && st->symsys) {
            st->symsys->unpause();
            g_os_thread_pause_applied = false;
        }

        if (!st || !st->stage_two_done || !st->gl_ready || !st->symsys) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        if (st->symsys->should_exit()) {
            break;
        }

        st->symsys->loop();

        // MMF more_buffer must run on this thread — never from the audio thread
        // (JIT/r12l1 deadlocks on kern/MMF locks and SFX go silent).
        service_push_feed_drains();

        if (st->jit_cpu_backend) {
            if ((++g_os.loop_counter % 16U) == 0U) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] %s exiting\n", kOsThreadName);
}

} // namespace

void start_os_thread() {
    if (g_os.started.load(std::memory_order_acquire)) {
        return;
    }

    auto &st = state();
    if (!st.symsys || !st.stage_two_done) {
        return;
    }

    g_os.stop_requested.store(false, std::memory_order_release);
    g_os.thread = std::thread(os_thread_main, &st);
    g_os.started.store(true, std::memory_order_release);

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] dedicated Symbian OS thread started (native Android/Qt model)\n");
}

void stop_os_thread() {
    if (!g_os.started.load(std::memory_order_acquire)) {
        return;
    }

    g_os.stop_requested.store(true, std::memory_order_release);

    auto &st = state();
    engine_request_exit_if_started(st);

    if (g_os.thread.joinable()) {
        g_os.thread.join();
    }

    g_os.started.store(false, std::memory_order_release);

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] Symbian OS thread stopped\n");
}

bool os_thread_is_running() {
    return g_os.started.load(std::memory_order_acquire);
}

void reset_os_thread_state() {
    stop_os_thread();
    reset_emulation_throttle();
    g_os_thread_pause_applied = false;
    g_os.~os_thread_state();
    new (&g_os) os_thread_state{};
}

} // namespace eka2l1::libretro
