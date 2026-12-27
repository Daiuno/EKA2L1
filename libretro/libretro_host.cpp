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
// queue on the main thread with a live GL context. The main thread enables
// immediate-submit for the whole retro_run frame so its own sync GL calls
// never self-deadlock waiting on the queue.

#include "libretro_host.h"
#include "libretro_input.h"
#include "libretro_engine.h"
#include "libretro_internal.h"
#include "libretro_audio.h"
#include "libretro_throttle.h"

#include <drivers/audio/libretro_stream_notify.h>

#include <common/thread.h>
#include <vfs/vfs.h>
#include <kernel/kernel.h>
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
    std::atomic<bool> exited{false};
    unsigned          loop_counter = 0;
};

os_thread_state g_os;
bool            g_os_thread_pause_applied = false;

void reset_os_thread_handle() {
    g_os.~os_thread_state();
    new (&g_os) os_thread_state{};
    g_os_thread_pause_applied = false;
}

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

        if (g_os.stop_requested.load(std::memory_order_acquire)) {
            break;
        }

        dispatch_pending_input(*st);
        st->symsys->loop();

        // MMF more_buffer must run on this thread — never from the audio thread
        // (JIT/r12l1 deadlocks on kern/MMF locks and SFX go silent).
        if (!g_os.stop_requested.load(std::memory_order_acquire)) {
            service_push_feed_drains();
        }

        // Guest idle: kernel already blocked on idle_event inside loop().
        // Sleep a bit extra so retro_run can pump GL; do not vsync-cap busy work.
        const bool guest_idle = st->symsys && st->symsys->get_kernel_system()
            && st->symsys->get_kernel_system()->crr_thread() == nullptr;
        if (guest_idle) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        if (st->jit_cpu_backend) {
            if ((++g_os.loop_counter % 16U) == 0U) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        } else if ((++g_os.loop_counter % 8U) == 0U) {
            std::this_thread::sleep_for(std::chrono::microseconds(400));
        } else {
            ++g_os.loop_counter;
        }
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] %s exiting\n", kOsThreadName);
    g_os.exited.store(true, std::memory_order_release);
}

enum class os_thread_release_mode {
    cooperative,
    immediate,
};

// Returns true when the OS thread handle was detached instead of joined.
bool release_os_thread(const os_thread_release_mode mode) {
    g_os.stop_requested.store(true, std::memory_order_release);
    if (mode == os_thread_release_mode::cooperative) {
        g_os.exited.store(false, std::memory_order_release);
    }

    auto &st = state();
    engine_request_exit_if_started(st);
    if (mode == os_thread_release_mode::cooperative) {
        quiesce_libretro_audio_for_shutdown();
    }

    prepare_graphics_shutdown_for_os_join(st);

    if (mode == os_thread_release_mode::cooperative) {
        constexpr auto kPollInterval = std::chrono::milliseconds(4);
        constexpr auto kMaxWait      = std::chrono::milliseconds(2000);
        const auto deadline = std::chrono::steady_clock::now() + kMaxWait;

        while (!g_os.exited.load(std::memory_order_acquire)) {
            prepare_graphics_shutdown_for_os_join(st);
            engine_request_exit_if_started(st);

            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }

            std::this_thread::sleep_for(kPollInterval);
        }
    } else {
        constexpr auto kPollInterval = std::chrono::milliseconds(4);
        constexpr auto kMaxWait      = std::chrono::milliseconds(500);
        const auto deadline = std::chrono::steady_clock::now() + kMaxWait;
        while (!g_os.exited.load(std::memory_order_acquire)
            && std::chrono::steady_clock::now() < deadline) {
            prepare_graphics_shutdown_for_os_join(st);
            engine_request_exit_if_started(st);
            std::this_thread::sleep_for(kPollInterval);
        }
    }

    bool detached = false;
    if (g_os.exited.load(std::memory_order_acquire)) {
        if (g_os.thread.joinable()) {
            g_os.thread.join();
        }
        if (mode == os_thread_release_mode::immediate) {
            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] Symbian OS thread exited before force-release\n");
        }
    } else if (g_os.thread.joinable()) {
        g_os.thread.detach();
        detached = true;
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] Symbian OS thread did not exit in time — detaching as last resort\n");
    }

    g_os.started.store(false, std::memory_order_release);
    g_os.exited.store(true, std::memory_order_release);
    reset_os_thread_handle();
    return detached;
}

} // namespace

void start_os_thread() {
    if (g_os.started.load(std::memory_order_acquire)) {
        return;
    }

    if (engine_reload_in_cooldown()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] start_os_thread blocked — teardown cooldown active\n");
        return;
    }

    auto &st = state();
    if (!st.symsys || !st.stage_two_done) {
        return;
    }

    g_os.stop_requested.store(false, std::memory_order_release);
    g_os.exited.store(false, std::memory_order_release);
    g_os.thread = std::thread(os_thread_main, &st);
    g_os.started.store(true, std::memory_order_release);

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] dedicated Symbian OS thread started (native Android/Qt model)\n");
}

void stop_os_thread() {
    if (!g_os.started.load(std::memory_order_acquire)) {
        return;
    }

    if (release_os_thread(os_thread_release_mode::cooperative)) {
        mark_engine_teardown_cooldown();
    }

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] Symbian OS thread stopped\n");
}

void force_release_os_thread_immediate() {
    if (!g_os.started.load(std::memory_order_acquire)) {
        return;
    }

    (void)release_os_thread(os_thread_release_mode::immediate);
}

bool os_shutdown_requested() {
    return g_os.stop_requested.load(std::memory_order_acquire);
}

void signal_os_thread_shutdown_async() {
    g_os.stop_requested.store(true, std::memory_order_release);
    auto &st = state();
    engine_request_exit_if_started(st);
}

bool os_thread_is_running() {
    return g_os.started.load(std::memory_order_acquire);
}

void reset_os_thread_state() {
    reset_emulation_throttle();
    g_os_thread_pause_applied = false;
    if (g_os.started.load(std::memory_order_acquire)) {
        stop_os_thread();
    }
}

} // namespace eka2l1::libretro
