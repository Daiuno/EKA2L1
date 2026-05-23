// SPDX-License-Identifier: GPL-3.0-or-later
//
// Symbian "OS thread" for the libretro core.
//
// The standalone Qt and Android frontends both run two background
// threads: a graphics thread that owns the GL context and runs
// `graphics_driver->run()` in an infinite loop, and an OS thread that
// runs `symsys->loop()` continuously. Symbian's window-server
// animation_scheduler queues `scr->redraw()` from inside the OS thread,
// and the graphics thread drains the resulting GL command queue.
//
// libretro frontends own the GLES context themselves (it's only valid
// inside `retro_run`/`context_reset`), so we collapse the graphics
// thread role onto the libretro main thread (see `libretro_video.cpp`).
// This file owns the OS thread, which now does exactly what Qt and
// Android do: run `symsys->loop()` and yield. There is no synchronous
// handshake with the main thread anymore — that used to gate every
// libretro frame on a full Symbian redraw, capping throughput well
// below 60 FPS even when CPU emulation had headroom.

#include "libretro_host.h"
#include "libretro_internal.h"
#include "libretro_options.h"
#include "libretro_screen.h"

#include <common/thread.h>
#include <cpu/arm_interface.h>
#include <kernel/kernel.h>
#include <kernel/process.h>
#include <kernel/thread.h>
#include <system/epoc.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace eka2l1::libretro {

namespace {

std::thread       g_os_thread;
std::atomic<bool> g_os_thread_stop{false};
std::atomic<bool> g_os_thread_running{false};
std::atomic<bool> g_os_thread_started{false};

// dyncom executes far fewer ARM instructions per wall-clock second than
// dynarmic. Batching several Symbian scheduler quanta per OS-thread spin
// helps the interpreter keep pace with real-time audio/video.
constexpr int kDyncomLoopsPerSpin  = 16;
constexpr int kDynarmicLoopsPerSpin = 1;

const char *thread_state_name(const eka2l1::kernel::thread_state value) {
    using eka2l1::kernel::thread_state;
    switch (value) {
        case thread_state::create: return "create";
        case thread_state::run: return "run";
        case thread_state::wait: return "wait";
        case thread_state::ready: return "ready";
        case thread_state::stop: return "stop";
        case thread_state::wait_fast_sema: return "wait_fast_sema";
        case thread_state::wait_mutex: return "wait_mutex";
        case thread_state::wait_condvar: return "wait_condvar";
        case thread_state::wait_mutex_suspend: return "wait_mutex_suspend";
        case thread_state::wait_fast_sema_suspend: return "wait_fast_sema_suspend";
        case thread_state::wait_condvar_suspend: return "wait_condvar_suspend";
        case thread_state::hold_mutex_pending: return "hold_mutex_pending";
        case thread_state::wait_dfc: return "wait_dfc";
        case thread_state::wait_hle: return "wait_hle";
        default: return "unknown";
    }
}

const char *svc_name_for_version(const epocver ver, const std::uint32_t ordinal) {
    if (ordinal == 0x00800000) return "wait_for_any_request";
    if (ordinal == 0x00800001) return "heap";
    if (ordinal == 0x00800002) return "heap_switch";
    if (ordinal == 0x00800005) return "active_scheduler";
    if (ordinal == 0x00800006) return "set_active_scheduler";
    if (ordinal == 0x00800008) return "trap_handler";
    if (ordinal == 0x00800009) return "set_trap_handler";

    if (ver >= epocver::epoc10) {
        switch (ordinal) {
            case 0x3A: return "request_signal";
            case 0xDE: return "thread_request_signal";
            default:   return "unknown";
        }
    }
    if (ver == epocver::epoc94) {
        switch (ordinal) {
            case 0x3B: return "request_signal";
            case 0xDD: return "thread_request_signal";
            case 0xDE: return "mutex_is_held";
            default:   return "unknown";
        }
    }
    if (ver == epocver::epoc93fp1 || ver == epocver::epoc93fp2) {
        switch (ordinal) {
            case 0x3B: return "request_signal";
            case 0x69: return "handle_close";
            case 0x6A: return "chunk_new";
            case 0x6B: return "chunk_adjust";
            case 0x6C: return "handle_open_object";
            case 0x6D: return "handle_duplicate";
            case 0x70: return "thread_open_by_id";
            case 0x72: return "thread_kill";
            case 0xDC: return "thread_request_signal";
            case 0xDD: return "mutex_is_held";
            case 0xDE: return "leave_start";
            default:   return "unknown";
        }
    }
    return "unknown";
}

void log_os_status(core_state &st, const std::uint64_t os_frame,
    const std::uint64_t insn_delta, const std::uint64_t zero_insn_streak) {
    auto *kern = st.symsys ? st.symsys->get_kernel_system() : nullptr;
    if (!kern) {
        return;
    }

    auto *thread        = kern->crr_thread();
    auto *process       = thread ? thread->owning_process() : nullptr;
    const char *t_state = thread ? thread_state_name(thread->current_state()) : "none";
    const std::string thread_name  = thread  ? thread->name()  : "none";
    const std::string process_name = process ? process->name() : "none";
    const std::uint32_t process_uid    = process ? process->get_uid() : 0;
    const int           remaining_ticks = thread ? thread->get_remaining_screenticks() : 0;
    const std::uint32_t last_svc       = thread ? thread->last_syscall() : 0;
    auto *ctx          = thread ? &thread->get_thread_context() : nullptr;
    auto *local_data   = thread ? thread->get_local_data() : nullptr;
    auto *cpu          = st.symsys ? st.symsys->get_cpu() : nullptr;
    const std::uint32_t cpu_pc      = cpu ? cpu->get_pc() : 0;
    const std::uint32_t cpu_lr      = cpu ? cpu->get_lr() : 0;
    const std::uint32_t cpu_r0      = cpu ? cpu->get_reg(0) : 0;
    const std::uint32_t ctx_pc      = ctx ? ctx->get_pc() : 0;
    const std::uint32_t ctx_lr      = ctx ? ctx->get_lr() : 0;
    const std::uint32_t trap_handler = local_data ? local_data->trap_handler.ptr_address() : 0;
    const int           leave_depth  = thread ? thread->get_leave_depth() : 0;
    const epocver       epoc_version = kern->get_epoc_version();

    std::size_t live_threads   = 0;
    std::size_t live_processes = 0;
    for (const auto &obj : kern->get_thread_list())  { if (obj) ++live_threads; }
    for (const auto &obj : kern->get_process_list()) { if (obj) ++live_processes; }

    EKA2L1_LR_LOG(RETRO_LOG_INFO,
        "[eka2l1-lr] OS status #%llu: insns=%llu zero_streak=%llu thread=\"%s\" "
        "state=%s ticks=%d process=\"%s\" uid=0x%08X threads=%zu processes=%zu "
        "epoc=%d last_svc=0x%X(%s) cpu_pc=0x%08X cpu_lr=0x%08X cpu_r0=0x%08X "
        "ctx_pc=0x%08X ctx_lr=0x%08X trap=0x%08X leave_depth=%d present_cb=%llu\n",
        static_cast<unsigned long long>(os_frame),
        static_cast<unsigned long long>(insn_delta),
        static_cast<unsigned long long>(zero_insn_streak),
        thread_name.c_str(), t_state, remaining_ticks,
        process_name.c_str(), process_uid, live_threads, live_processes,
        static_cast<int>(epoc_version), last_svc,
        svc_name_for_version(epoc_version, last_svc),
        cpu_pc, cpu_lr, cpu_r0, ctx_pc, ctx_lr, trap_handler, leave_depth,
        static_cast<unsigned long long>(present_callback_count()));
}

void os_thread_main() {
    eka2l1::common::set_thread_name("EKA2L1 OS");
    eka2l1::common::set_thread_priority(eka2l1::common::thread_priority_high);

    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] OS thread started\n");
    g_os_thread_running.store(true, std::memory_order_release);

    std::uint64_t            os_loop_frames   = 0;
    std::uint64_t            zero_insn_streak = 0;
    eka2l1::kernel::thread  *last_thread      = nullptr;
    eka2l1::kernel::process *last_process     = nullptr;

    while (!g_os_thread_stop.load(std::memory_order_acquire)) {
        auto &st = state();
        if (!st.symsys || !st.stage_two_done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const bool dyncom_mode = (options().cpu_backend == 0);
        const int  loops_per_spin = dyncom_mode ? kDyncomLoopsPerSpin : kDynarmicLoopsPerSpin;

        std::uint64_t insn_delta_safe = 0;
        eka2l1::kernel_system *kern_after = nullptr;
        eka2l1::kernel::thread *current_thread = nullptr;
        eka2l1::kernel::process *current_process = nullptr;

        for (int spin = 0; spin < loops_per_spin; ++spin) {
            // Symbian's animation_scheduler may call `scr->redraw(driver)`
            // from inside `loop()` whenever apps make window-server requests;
            // the resulting GL commands sit in the queue until the libretro
            // main thread pumps them.
            st.symsys->loop();

            auto *cpu = st.symsys->get_cpu();
            insn_delta_safe += cpu ? cpu->get_num_instruction_executed() : 0;

            kern_after = st.symsys->get_kernel_system();
            current_thread  = kern_after ? kern_after->crr_thread() : nullptr;
            current_process = current_thread ? current_thread->owning_process() : nullptr;

            if (st.symsys->should_exit()) {
                break;
            }

            // JIT path: one quantum per spin is enough. For dyncom, keep
            // chewing through runnable threads until the batch budget is
            // exhausted or the scheduler goes idle.
            if (!dyncom_mode) {
                break;
            }
            if (!current_thread) {
                break;
            }
        }

        const std::uint64_t os_frame = ++os_loop_frames;
        // dyncom/dynarmic expose instructions executed by the last run(),
        // not a monotonic counter; insn_delta_safe sums the batch.
        if (insn_delta_safe == 0) {
            ++zero_insn_streak;
        } else {
            zero_insn_streak = 0;
        }

        const bool ctx_changed =
            (current_thread != last_thread) || (current_process != last_process);

        if (os_frame <= 5 || ctx_changed || (os_frame % 600) == 0 ||
            (zero_insn_streak > 0 && (zero_insn_streak % 1200) == 0)) {
            log_os_status(st, os_frame, insn_delta_safe, zero_insn_streak);
            last_thread  = current_thread;
            last_process = current_process;
        }

        // Match Qt/Android: keep driving runnable Symbian threads even
        // when a quantum only executes SVC/HLE work and the ARM
        // instruction counter doesn't move. Only sleep when the
        // scheduler has no thread to run. dyncom already batched above,
        // so avoid an extra yield when we made forward progress.
        if (!current_thread) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } else if (insn_delta_safe == 0) {
            if (dyncom_mode) {
                // Brief pause so the libretro main thread can pump GL/audio
                // when the interpreter is waiting on kernel HLE/SVC work.
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            } else {
                std::this_thread::yield();
            }
        }

        if (st.symsys->should_exit()) {
            break;
        }
    }

    g_os_thread_running.store(false, std::memory_order_release);
    EKA2L1_LR_LOG(RETRO_LOG_INFO, "[eka2l1-lr] OS thread exiting\n");
}

} // namespace

void notify_os_display_pass_complete() {
    // Deprecated; the synchronous redraw handshake has been removed (see
    // top-of-file comment). Kept as an exported symbol to avoid breaking
    // any caller still linking against an older header.
}

std::size_t wait_for_os_display_pass() {
    // Deprecated. Returns 0 lists pumped because there is no longer a
    // wait phase — `render_frame()` pumps the GL queue once per
    // libretro frame and trusts Symbian's animation_scheduler to keep
    // it filled. Old call sites that still go through this function
    // simply skip the busy wait.
    return 0;
}

void tick_symbian_on_main_thread() {
    // Deprecated: running symsys->loop() on the libretro main thread
    // would block RetroArch (one quantum can run millions of ARM
    // instructions). CPU emulation lives on the OS thread.
}

void start_os_thread() {
    bool expected = false;
    if (!g_os_thread_started.compare_exchange_strong(expected, true)) {
        return;
    }

    g_os_thread_stop.store(false, std::memory_order_release);
    g_os_thread = std::thread(os_thread_main);
}

void stop_os_thread() {
    if (!g_os_thread_started.exchange(false)) {
        return;
    }

    g_os_thread_stop.store(true, std::memory_order_release);
    if (g_os_thread.joinable()) {
        g_os_thread.join();
    }
    g_os_thread_stop.store(false, std::memory_order_release);
}

} // namespace eka2l1::libretro
