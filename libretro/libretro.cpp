// SPDX-License-Identifier: GPL-3.0-or-later
//
// EKA2L1 libretro core — top-level entry points.
//
// This file holds the 18 mandatory libretro API symbols and orchestrates the
// other modules (paths / input / audio / video / options). The actual heavy
// lifting happens inside EKA2L1's existing engine; the libretro core is
// essentially a thin head that wires emulator I/O up to the frontend.

#include "libretro_eka2l1.h"
#include "libretro_engine.h"
#include "libretro_throttle.h"
#include "libretro_host.h"
#include "libretro_screen.h"
#include "libretro_internal.h"
#include "libretro_audio.h"
#include "libretro_emu_window.h"
#include "libretro_input.h"
#include "libretro_options.h"
#include "libretro_paths.h"
#include "libretro_video.h"

#include <drivers/graphics/backend/ogl/graphics_ogl.h>

#include <common/log.h>
#include <common/path.h>
#include <common/types.h>
#include <config/app_settings.h>
#include <config/config.h>
#include <drivers/graphics/graphics.h>
#include <drivers/sensor/sensor.h>
// Pull in vfs before kernel/applist; they reference symfile / drive_action.
#include <vfs/vfs.h>
#include <kernel/kernel.h>
#include <package/manager.h>
#include <services/applist/applist.h>
#include <system/devices.h>
#include <system/epoc.h>
#include <utils/apacmd.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace eka2l1::libretro {

// ===========================================================================
// Frontend callbacks (definitions live here; externs in libretro_internal.h)
// ===========================================================================
retro_environment_t        env_cb         = nullptr;
retro_video_refresh_t      video_cb       = nullptr;
retro_audio_sample_t       audio_cb       = nullptr;
retro_audio_sample_batch_t audio_batch_cb = nullptr;
retro_input_poll_t         input_poll_cb  = nullptr;
retro_input_state_t        input_state_cb = nullptr;
retro_log_printf_t         log_cb         = nullptr;

namespace {

// ---- Synthetic content-path parser ----------------------------------------
//
// libretro frontends pass a single file path through retro_game_info::path.
// Symbian doesn't have a "one game = one file" model, so we overload the
// path with optional schemes:
//
//   uid:0xXXXXXXXX   -> launch an already-installed app by Symbian UID.
//   uid:<decimal>    -> same, decimal UID.
//   pkg:<abs-path>   -> install the .sis/.sisx + autorun via UID.
//   ngage:<abs-folder> -> install original N-Gage (1.0 / S60v1) game-card dump
//                         folder (system/apps/…) + autorun.
//   <raw path>         -> if extension matches .sis/.sisx/.n-gage/.nge/.app:
//                         treat as `pkg:` (.n-gage = N-Gage 2.0 service package);
//                         otherwise treat the path as a Symbian content document
//                         (deferred to engine).
struct parsed_path {
    core_state::pending_action action = core_state::pending_action::none;
    std::string                arg;
    std::uint32_t              uid = 0;
};

bool ends_with_ci(const std::string &s, const char *suffix) {
    const std::size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(s[s.size() - n + i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(suffix[i])));
        if (a != b) return false;
    }
    return true;
}

parsed_path parse_content_path(const std::string &path) {
    parsed_path out;
    if (path.empty()) return out;

    if (path.rfind("uid://", 0) == 0 || path.rfind("uid:", 0) == 0) {
        out.action = core_state::pending_action::launch_uid;
        const std::size_t prefix = (path.rfind("uid://", 0) == 0) ? 6u : 4u;
        out.arg = path.substr(prefix);
        while (!out.arg.empty() && (out.arg.front() == '/' || out.arg.front() == '\\')) {
            out.arg.erase(0, 1);
        }
        try {
            const int base = (out.arg.rfind("0x", 0) == 0 || out.arg.rfind("0X", 0) == 0) ? 16 : 10;
            out.uid = static_cast<std::uint32_t>(std::stoul(out.arg, nullptr, base));
        } catch (...) {
            out.uid = 0;
        }
        return out;
    }
    if (path.rfind("pkg:", 0) == 0) {
        out.action = core_state::pending_action::install_pkg;
        out.arg    = path.substr(4);
        return out;
    }
    if (path.rfind("ngage:", 0) == 0) {
        out.action = core_state::pending_action::install_ngage;
        out.arg    = path.substr(6);
        return out;
    }

    // No scheme: classify by extension.
    if (ends_with_ci(path, ".sis") || ends_with_ci(path, ".sisx") ||
        ends_with_ci(path, ".nge") || ends_with_ci(path, ".n-gage") ||
        ends_with_ci(path, ".app")) {
        out.action = core_state::pending_action::autoexec_path;
        out.arg    = path;
        return out;
    }

    // Unknown shape — leave as "none" so retro_load_game just keeps the boot
    // screen up. The frontend can subsequently call retro_eka2l1_launch_app().
    out.arg = path;
    return out;
}

// Replays the deferred action recorded by retro_load_game. Returns true if
// the boot continues normally (i.e. don't tear down on failure); the actual
// "did we launch a game?" is reflected in st.target_app_uid.
void execute_pending_action(core_state &st) {
    switch (st.launch_action) {
        case core_state::pending_action::none:
            return;
        case core_state::pending_action::launch_uid: {
            if (st.target_app_uid == 0) {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] invalid launch UID (use uid:0xXXXXXXXX or "
                    "uid://0xXXXXXXXX, not uid:// with extra slashes only)\n");
                break;
            }
            if (launch_app_in_session(st.target_app_uid)) {
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] launched installed app UID=0x%08X\n",
                    st.target_app_uid);
            } else {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] cannot launch UID=0x%08X (not installed?)\n",
                    st.target_app_uid);
                if (eka2l1::libretro::log_cb) {
                    eka2l1::libretro::log_cb(RETRO_LOG_ERROR, "[EKA2L1] Firmware doesn't support Symbian App, launch_app_in_session");
                }
            }
            break;
        }
        case core_state::pending_action::install_pkg:
        case core_state::pending_action::autoexec_path: {
            retro_eka2l1_install_game_result install_result{};
            const auto rc = retro_eka2l1_install_game(st.launch_arg.c_str(), &install_result);
            if (rc != RETRO_EKA2L1_INSTALL_OK) {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] install_game failed (%d) for %s\n",
                    rc, st.launch_arg.c_str());
                break;
            }
            const std::uint32_t uid = install_result.app.uid;
            if (uid && launch_app_in_session(uid)) {
                st.target_app_uid = uid;
                EKA2L1_LR_LOG(RETRO_LOG_INFO,
                    "[eka2l1-lr] installed and launched app UID=0x%08X\n", uid);
            } else {
                EKA2L1_LR_LOG(RETRO_LOG_WARN,
                    "[eka2l1-lr] installed %s but cannot auto-launch — "
                    "use retro_eka2l1_launch_app(uid) manually\n",
                    st.launch_arg.c_str());
            }
            break;
        }
        case core_state::pending_action::install_ngage: {
            retro_eka2l1_install_game_result install_result{};
            const auto rc = retro_eka2l1_install_game(st.launch_arg.c_str(), &install_result);
            if (rc != RETRO_EKA2L1_INSTALL_OK) {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] install_game failed (%d) for %s\n",
                    rc, st.launch_arg.c_str());
            }
            // N-Gage cards still need a manual app UID to launch; defer.
            break;
        }
    }
    st.launch_action = core_state::pending_action::none;
    st.launch_arg.clear();
}

// Fallback logger used until (and if) the frontend exposes its log API.
RETRO_CALLCONV void fallback_log(enum retro_log_level /*level*/, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

constexpr const char *kCoreName        = "EKA2L1";
constexpr const char *kCoreVersion     = "0.0.1";
constexpr const char *kValidExtensions = "sis|sisx|n-gage|nge|app|symbian";

} // namespace

void complete_deferred_game_boot(core_state &st) {
    if (!st.game_loaded || !st.gl_ready || !st.symsys) {
        return;
    }

    const bool was_stage_two_done = st.stage_two_done;
    const bool needs_boot = !st.stage_two_done
        || (!st.stage_two_extension_only && !os_thread_is_running());
    if (!needs_boot) {
        return;
    }

    if (!engine_stage_two(st)) {
        EKA2L1_LR_LOG(RETRO_LOG_ERROR,
            "[eka2l1-lr] complete_deferred_game_boot: engine_stage_two failed\n");
        return;
    }

    engine_clear_teardown_cooldown();

    if (!was_stage_two_done) {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] complete_deferred_game_boot: stage two finished\n");
    } else {
        EKA2L1_LR_LOG(RETRO_LOG_INFO,
            "[eka2l1-lr] complete_deferred_game_boot: restarted runtime workers\n");
    }

    if (!was_stage_two_done
        || st.launch_action != core_state::pending_action::none) {
        execute_pending_action(st);
    }
}

core_state &state() {
    static core_state inst;
    return inst;
}

} // namespace eka2l1::libretro

// ===========================================================================
// Public libretro entry points (C linkage)
// ===========================================================================

using namespace eka2l1::libretro;

extern "C" {

RETRO_API void retro_set_environment(retro_environment_t cb) {
    env_cb = cb;

    bool no_game = false;
    cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);

    set_core_options();

    static const struct retro_subsystem_info subsystems[] = { { NULL } };
    cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void *)subsystems);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) {
    video_cb = cb;
}

RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb) {
    audio_cb = cb;
}

RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
    audio_batch_cb = cb;
}

RETRO_API void retro_set_input_poll(retro_input_poll_t cb) {
    input_poll_cb = cb;
}

RETRO_API void retro_set_input_state(retro_input_state_t cb) {
    input_state_cb = cb;
}

RETRO_API void retro_init(void) {
    retro_log_callback logging{};
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
        log_cb = logging.log;
    } else {
        // Variadic, non-capturing fallback. Must be a plain function — Clang
        // cannot synthesise a variadic stdcall thunk from a lambda.
        log_cb = &fallback_log;
    }

    const char *system_dir = nullptr;
    const char *save_dir   = nullptr;
    if (env_cb) {
        env_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir);
        env_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY,   &save_dir);
    }
    auto &st = state();
    if (system_dir) st.system_dir = system_dir;
    if (save_dir)   st.save_dir   = save_dir;

    update_options_from_frontend();
    set_input_descriptors();

    if (env_cb) {
        unsigned min_latency_ms = 64;
        env_cb(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY, &min_latency_ms);
    }
}

RETRO_API void retro_deinit(void) {
    auto &st = state();

    // retro_unload_game() already tears the session down; avoid a second
    // stop_os_thread join when the frontend unloads then immediately deinits.
    if (!st.symsys && !st.stage_one_started && !os_thread_is_running()) {
        reset_input_dialog_frontend();
        clear_extension_caches();
        env_cb         = nullptr;
        video_cb       = nullptr;
        audio_cb       = nullptr;
        audio_batch_cb = nullptr;
        input_poll_cb  = nullptr;
        input_state_cb = nullptr;
        log_cb         = nullptr;
        std::memset(&hw_render, 0, sizeof(hw_render));
        return;
    }

    engine_prepare_shutdown_threads(st);
    {
        std::lock_guard<std::mutex> guard(st.lock);
        engine_shutdown_game_session(st);
    }
    reset_input_dialog_frontend();
    clear_extension_caches();

    env_cb         = nullptr;
    video_cb       = nullptr;
    audio_cb       = nullptr;
    audio_batch_cb = nullptr;
    input_poll_cb  = nullptr;
    input_state_cb = nullptr;
    log_cb         = nullptr;
    std::memset(&hw_render, 0, sizeof(hw_render));
}

RETRO_API unsigned retro_api_version(void) {
    return RETRO_API_VERSION;
}

RETRO_API void retro_get_system_info(struct retro_system_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name     = kCoreName;
    info->library_version  = kCoreVersion;
    info->valid_extensions = kValidExtensions;
    info->need_fullpath    = true;     // we open the file ourselves
    info->block_extract    = false;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info) {
    auto &st = state();
    info->geometry.base_width   = st.fb_width;
    info->geometry.base_height  = st.fb_height;
    info->geometry.max_width    = st.fb_width ? st.fb_width : 640;
    info->geometry.max_height   = st.fb_height ? st.fb_height : 480;
    info->geometry.aspect_ratio = (float)st.fb_width / st.fb_height;
    info->timing.fps            = 60.0;
    info->timing.sample_rate    = 44100.0;
}

RETRO_API void retro_set_controller_port_device(unsigned /*port*/, unsigned /*device*/) {
    // Single-port keypad device; nothing to switch.
}

RETRO_API void retro_reset(void) {
    auto &st = state();
    const bool restart_os = os_thread_is_running();
    if (restart_os) {
        stop_os_thread();
    }
    if (st.symsys) {
        st.symsys->reset();
    }
    if (restart_os && st.stage_two_done) {
        start_os_thread();
    }
}

RETRO_API void retro_run(void) {
    auto &st = state();
    static std::uint64_t run_serial = 0;
    const std::uint64_t frame = ++run_serial;

    sync_throttle_from_runloop();

    EKA2L1_LR_TRACE("retro_run #%llu enter", static_cast<unsigned long long>(frame));

    if (poll_pending_environment_shutdown()) {
        EKA2L1_LR_TRACE("retro_run #%llu: SHUTDOWN delivered", static_cast<unsigned long long>(frame));
        return;
    }

    bool updated = false;
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
        EKA2L1_LR_TRACE("retro_run #%llu: options updated", static_cast<unsigned long long>(frame));
        update_options_from_frontend();
    }

    if (st.first_frame) {
        EKA2L1_LR_TRACE("retro_run #%llu: SET_PIXEL_FORMAT", static_cast<unsigned long long>(frame));
        enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
        if (env_cb) {
            env_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
        }
        st.first_frame = false;
    }

    if (st.game_loaded && st.gl_ready) {
        complete_deferred_game_boot(st);
    }

    auto *ogl_drv = dynamic_cast<eka2l1::drivers::ogl_graphics_driver *>(
        st.graphics_driver.get());
    const bool gl_immediate = st.gl_ready && ogl_drv;

    if (gl_immediate) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(true);
    }

    // Drain OS-thread GL work before input, then again after (navigation may
    // queue sync create_bitmap on the OS thread during poll_input).
    if (st.gl_ready && st.graphics_driver) {
        pump_all_pending_graphics(st);
    }

    flush_pending_dialog_submits();
    poll_input();

    if (st.gl_ready && st.graphics_driver) {
        pump_all_pending_graphics(st);
    }

    render_frame();

    if (gl_immediate) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(false);
    }

    touch_run_heartbeat();

    EKA2L1_LR_TRACE("retro_run #%llu leave", static_cast<unsigned long long>(frame));
}

RETRO_API size_t retro_serialize_size(void) {
    // EKA2L1's chunkyseri-based state would need its real size; for the MVP
    // we report zero to opt out of save-states. This can be revisited once
    // the core actually boots commercial games.
    return 0;
}

RETRO_API bool retro_serialize(void * /*data*/, size_t /*size*/) {
    return false;
}

RETRO_API bool retro_unserialize(const void * /*data*/, size_t /*size*/) {
    return false;
}

RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned /*index*/, bool /*enabled*/, const char * /*code*/) {}

RETRO_API bool retro_load_game(const struct retro_game_info *game) {
    auto &st = state();

    if (engine_reload_in_cooldown()) {
        EKA2L1_LR_LOG(RETRO_LOG_WARN,
            "[eka2l1-lr] retro_load_game blocked — teardown cooldown active\n");
        return false;
    }

    {
        std::lock_guard<std::mutex> guard(st.lock);
        st.load_generation.fetch_add(1ULL, std::memory_order_acq_rel);
        st.pending_environment_shutdown.store(false, std::memory_order_release);
        engine_reset_stale_session_for_reload(st);
    }

    engine_clear_teardown_cooldown();

    // The frontend MAY pass game == nullptr (RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME
    // we advertise in retro_set_environment). In that case we boot the
    // Symbian system to a usable state and rely on the frontend calling
    // retro_eka2l1_launch_app(uid) explicitly afterwards.
    {
        std::lock_guard<std::mutex> guard(st.lock);
        if (game && game->path) {
            st.content_path = game->path;
            const parsed_path parsed = parse_content_path(st.content_path);
            st.launch_action = parsed.action;
            st.launch_arg    = parsed.arg;
            st.target_app_uid = parsed.uid;

            EKA2L1_LR_LOG(RETRO_LOG_INFO,
                "[eka2l1-lr] retro_load_game: action=%d arg=\"%s\" uid=0x%08X\n",
                (int)parsed.action, parsed.arg.c_str(), parsed.uid);
        } else {
            st.content_path.clear();
            st.launch_action = core_state::pending_action::none;
            st.launch_arg.clear();
            st.target_app_uid = 0;
        }
    }

    // engine_stage_one: cwd = <EKA2L1>/, cfg.storage = data/ (Android layout),
    // then init_hw_render → do_init() loads resources/sprite_norm.* from emu root.
    if (!engine_stage_one(st)) {
        return false;
    }

    // Must not hold st.lock: SET_HW_RENDER may call context_reset synchronously,
    // and on_context_reset also locks st.lock (would deadlock the runloop).
    if (!init_hw_render()) {
        std::lock_guard<std::mutex> guard(st.lock);
        st.app_settings.reset();
        st.symsys.reset();
        st.config = nullptr;
        st.stage_one_started = false;
        return false;
    }

    {
        std::lock_guard<std::mutex> guard(st.lock);
        // retro_load_game owns the session from here — not extension-only.
        st.extension_session_owned = false;
        st.extension_session_refs = 0;
        st.window = std::make_unique<libretro_emu_window>(st.fb_width, st.fb_height);
        // Stage two depends on a usable graphics driver. The driver is created
        // from `on_context_reset` once the frontend has the GL context live; we
        // defer the rest of the setup until the first `retro_run` after that.
        st.game_loaded = true;
    }

    complete_deferred_game_boot(st);

    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info *, size_t) {
    return false;
}

RETRO_API void retro_unload_game(void) {
    auto &st = state();
    engine_prepare_shutdown_threads(st);
    {
        std::lock_guard<std::mutex> guard(st.lock);
        engine_shutdown_game_session(st);
    }
    reset_input_dialog_frontend();
}

RETRO_API unsigned retro_get_region(void) {
    return RETRO_REGION_NTSC;
}

RETRO_API void *retro_get_memory_data(unsigned /*id*/) {
    return nullptr;
}

RETRO_API size_t retro_get_memory_size(unsigned /*id*/) {
    return 0;
}

} // extern "C"
