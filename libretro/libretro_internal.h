// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared declarations for the EKA2L1 libretro core. Anything that crosses
// translation-unit boundaries lives here so we keep libretro.cpp focused on
// the public 18 entry points.

#pragma once

#include <libretro.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#include <fmt/format.h>

namespace eka2l1 {
class system;

namespace config {
    struct state;
    class app_settings;
}

namespace drivers {
    class graphics_driver;
    class audio_driver;
    class sensor_driver;
}
}

namespace eka2l1::libretro {

// HW FBO / SET_GEOMETRY upper bound. WServ UI scale uses the same cap so
// FreeType can rasterize near phone resolution instead of native 240p.
constexpr std::uint32_t kMaxFbWidth  = 1920;
constexpr std::uint32_t kMaxFbHeight = 1920;

// Forward declarations -----------------------------------------------------
class libretro_emu_window;
class libretro_audio_driver;

// Frontend callbacks (filled in by libretro.cpp's `retro_set_*`)
extern retro_environment_t        env_cb;
extern retro_video_refresh_t      video_cb;
extern retro_audio_sample_t       audio_cb;
extern retro_audio_sample_batch_t audio_batch_cb;
extern retro_input_poll_t         input_poll_cb;
extern retro_input_state_t        input_state_cb;

extern retro_log_printf_t         log_cb;

// Render context ----------------------------------------------------------
extern retro_hw_render_callback   hw_render;

// Global core state -------------------------------------------------------
struct core_state {
    std::unique_ptr<eka2l1::system>              symsys;
    std::unique_ptr<eka2l1::drivers::graphics_driver> graphics_driver;
    std::unique_ptr<libretro_audio_driver>       audio_driver;
    std::unique_ptr<eka2l1::drivers::sensor_driver> sensor_driver;
    std::unique_ptr<libretro_emu_window>         window;
    std::unique_ptr<eka2l1::config::app_settings> app_settings;

    eka2l1::config::state *config = nullptr;

    bool game_loaded   = false;
    bool stage_one_started = false; // symsys->startup() completed (cpu/kern live)
    bool stage_two_done = false;
    bool stage_two_extension_only = false; // metadata APIs — no OS/audio threads
    bool gl_ready      = false;
    bool first_frame   = true;
    bool jit_cpu_backend = false; // dynarmic — OS thread yields more often

    std::string system_dir;
    std::string save_dir;
    std::string content_path;

    // Deferred-launch description for `retro_load_game`.
    //
    // We can't fully install/launch from inside `retro_load_game` because the
    // GL context isn't live yet (the frontend wires it via
    // `retro_hw_render_callback::context_reset`). The work is instead replayed
    // inside `retro_run` once `stage_two_done == true`.
    enum class pending_action {
        none = 0,
        launch_uid,     // path = `uid:0xXXXXXXXX`        — launch installed app.
        install_pkg,    // path = `pkg:/abs/path.sis|.app` — install .sis + autorun.
        install_ngage,  // path = `ngage:/abs/folder` — install original N-Gage (1.0)
                        // game-card dump (system/apps/…) + autorun.
        autoexec_path,  // path = raw `.sis/.sisx/.n-gage/.nge/.app` — same as
                        // install_pkg (.n-gage = N-Gage 2.0 service package).
    };
    pending_action launch_action = pending_action::none;
    std::string    launch_arg;          // payload (path or "0x...").
    std::uint32_t  target_app_uid = 0;  // resolved app UID for launch_uid /
                                        // last-installed package.

    // Current video output size (filled by the emu_window on resize).
    std::uint32_t fb_width  = 640;
    std::uint32_t fb_height = 480;

    // Engine session owned by retro_eka2l1_* when the frontend has not called
    // retro_load_game yet. Lives across management calls until shutdown_engine
    // / retro_deinit / retro_load_game. Refcount tracks in-flight extension calls.
    bool extension_session_owned = false;
    int  extension_session_refs  = 0;

    // Guest Symbian app launched via retro_load_game / launch_app_in_session.
    std::atomic<bool> guest_app_running{false};
    std::uint32_t     guest_app_uid = 0;
    // Set from the OS thread when the guest app dies abnormally; consumed in
    // retro_run to tear down workers and signal the frontend (without
    // RETRO_ENVIRONMENT_SHUTDOWN — that races with reload on ManicEmu).
    std::atomic<bool> pending_environment_shutdown{false};
    std::atomic<bool> guest_shutdown_scheduled{false};
    std::atomic<std::uint64_t> load_generation{0};
    std::uint64_t               crash_at_load_generation = 0;

    std::mutex lock;
};

// Persisted config for stage_one (survives extension teardown of symsys).
eka2l1::config::state &extension_config_storage();

// Clear extension API string caches and persisted cfg between core sessions.
void clear_extension_caches();
void reset_extension_config_storage();

// Tear down a game or full core session. Call engine_prepare_shutdown_threads()
// first (without holding st.lock), then invoke this under st.lock.
void engine_prepare_shutdown_threads(core_state &st);

core_state &state();

// Drain all pending GL command lists (must run on the libretro main thread).
std::size_t pump_all_pending_graphics(core_state &st);

// Abort sync GL waiters and drain queued commands. Call on the libretro main
// thread immediately before joining the Symbian OS thread (see stop_os_thread).
void prepare_graphics_shutdown_for_os_join(core_state &st);

// Full GL session cleanup on the libretro main thread (screen textures, pump,
// frontend GL bindings). When gpu_finish is true, also calls glFinish() once
// (guest-crash path — avoids dangling GPU work on iOS).
void release_hw_graphics_resources(core_state &st, bool gpu_finish);

// After a worker thread was force-detached, block retro_load_game / stage_one
// for a short window so the frontend cannot reload while cleanup is still running.
bool engine_reload_in_cooldown();
void mark_engine_teardown_cooldown();
void engine_clear_teardown_cooldown();

// Finish stage two + OS thread once GL is live (also restarts a missing OS thread).
void complete_deferred_game_boot(core_state &st);

// Tear down pending Symbian dialog callbacks (unload / deinit).
void reset_input_dialog_frontend(void);

// Apply host submit_input / submit_question queued from UI thread (retro_run only).
void flush_pending_dialog_submits(void);

// Drop runtime workers and tear down a stale symsys when retro_unload_game was
// skipped (e.g. after guest-crash SHUTDOWN).
void engine_reset_stale_session_for_reload(core_state &st);

// Logging helper (cheap, ASCII-only). Engine LOG_* uses spdlog; this macro is
// for the libretro glue layer (bootstrap, GL, extension API) before/without
// engine_stage_one. Disabled entirely when CMAKE sets DISABLE_LOGGING.
//
// EKA2L1_LR_LOG      — printf-style only (%s, %d, %u, %p, …). Arguments must
//                      be POD / C strings; never pass std::string or use {}.
// EKA2L1_LR_LOG_FMT  — fmt-style ({}). Formats into a temporary std::string,
//                      then forwards one "%s" to EKA2L1_LR_LOG (safe for
//                      std::string, pointers, custom fmt types).
#if defined(DISABLE_LOGGING)
#define EKA2L1_LR_LOG(level, ...)     do {} while (0)
#define EKA2L1_LR_LOG_FMT(level, ...)  do {} while (0)
#define EKA2L1_LR_TRACE(...)           do {} while (0)
#else
#define EKA2L1_LR_LOG(level, ...)                                \
    do {                                                         \
        if (eka2l1::libretro::log_cb) {                          \
            eka2l1::libretro::log_cb((level), __VA_ARGS__);      \
        } else {                                                 \
            std::fprintf(stderr, __VA_ARGS__);                   \
        }                                                        \
    } while (0)

#define EKA2L1_LR_LOG_FMT(level, ...)                            \
    EKA2L1_LR_LOG((level), "%s\n",                               \
        fmt::format(__VA_ARGS__).c_str())

// Step-by-step tracing is intentionally opt-in; enabling it in normal runs
// floods the iOS log because retro_run is called once per frame.
#if defined(EKA2L1_LR_ENABLE_TRACE)
#define EKA2L1_LR_TRACE(...)                                     \
    EKA2L1_LR_LOG_FMT(RETRO_LOG_INFO, "[eka2l1-lr][trace] " __VA_ARGS__)
#else
#define EKA2L1_LR_TRACE(...) do {} while (0)
#endif
#endif

} // namespace eka2l1::libretro
