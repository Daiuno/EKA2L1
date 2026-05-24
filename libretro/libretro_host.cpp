// SPDX-License-Identifier: GPL-3.0-or-later
//
// Symbian scheduler driver for the libretro core (single-thread model).
//
// Standalone Qt/Android use two background threads: one owns GL and drains
// the command queue, the other runs symsys->loop(). libretro only has a
// valid GLES context on the frontend thread inside retro_run, so we run
// symsys->loop() there too.
//
// Sync GL (create_bitmap, etc.) blocks until the graphics thread dispatches
// the command. On a background OS thread that deadlocks because nobody pumps
// the queue. With libretro_gl_set_immediate_submit(true) on the main thread,
// submit_command_list dispatches inline and sync ITC calls return without
// waiting — same end result as Qt's dedicated graphics thread, zero IPC.

#include "libretro_host.h"
#include "libretro_audio.h"
#include "libretro_internal.h"
#include "libretro_options.h"

#include <kernel/kernel.h>
#include <kernel/thread.h>
#include <system/epoc.h>

#include <chrono>

namespace eka2l1::libretro {

namespace {

// Wall-clock budget per retro_run for ARM emulation. Leaves headroom for
// audio resample + GL composite within a 60 Hz frame (~16.7 ms).
constexpr int kDyncomFrameBudgetMs   = 14;
constexpr int kDynarmicFrameBudgetMs = 8;

void run_symbian_loops(core_state &st, const int budget_ms) {
    if (!st.symsys || !st.stage_two_done) {
        return;
    }

    const bool dyncom_mode = (options().cpu_backend == 0);
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(budget_ms);

    int loop_counter = 0;

    do {
        st.symsys->loop();
        ++loop_counter;

        if (st.symsys->should_exit()) {
            break;
        }

        if (st.audio_driver) {
            const unsigned interval =
                st.audio_driver->service_interval_hint();
            if ((loop_counter % static_cast<int>(interval)) == 0) {
                st.audio_driver->service_carry();
            }
        }

        if (!dyncom_mode) {
            break;
        }

        auto *kern = st.symsys->get_kernel_system();
        if (!kern || !kern->crr_thread()) {
            break;
        }
    } while (std::chrono::steady_clock::now() < deadline);

    if (!dyncom_mode && st.audio_driver) {
        st.audio_driver->service_carry();
    }
}

} // namespace

void run_symbian_frame(core_state &st) {
    const bool dyncom_mode = (options().cpu_backend == 0);
    run_symbian_loops(st, dyncom_mode ? kDyncomFrameBudgetMs : kDynarmicFrameBudgetMs);
}

void notify_os_display_pass_complete() {}

std::size_t wait_for_os_display_pass() {
    return 0;
}

void start_os_thread() {
    // Single-thread model: symsys->loop() runs inside retro_run().
}

void stop_os_thread() {}

} // namespace eka2l1::libretro
