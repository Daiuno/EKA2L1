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
//   ngage:<abs-path> -> install N-Gage 2.0 game card folder + autorun.
//   <raw path>       -> if extension matches .sis/.sisx/.n-gage/.nge/.app:
//                       treat as `pkg:` ; otherwise treat the path as a
//                       Symbian content document (deferred to engine).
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

// Walk the registered apps and return the first one matching `package_uid`
// (because installing a sis often registers the binary under a different
// UID than the package UID). Returns 0 if none was found.
std::uint32_t find_app_uid_after_install(core_state &st, std::uint32_t /*pkg_uid*/) {
    // Heuristic: pick the newest user-app (non-system, drive != Z). Real
    // mapping from package -> app would require parsing the sis registry;
    // the package object's UID doesn't cleanly identify the app entry.
    auto *kern = st.symsys ? st.symsys->get_kernel_system() : nullptr;
    if (!kern) return 0;
    auto *alserv = reinterpret_cast<eka2l1::applist_server *>(
        kern->get_by_name<eka2l1::service::server>(
            eka2l1::get_app_list_server_name_by_epocver(kern->get_epoc_version())));
    if (!alserv) return 0;
    std::uint32_t best = 0;
    for (auto &reg : alserv->get_registerations()) {
        if (reg.caps.is_hidden) continue;
        if (reg.land_drive == ::drive_z) continue;
        best = reg.mandatory_info.uid;  // latest scan wins
    }
    return best;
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
            }
            break;
        }
        case core_state::pending_action::install_pkg:
        case core_state::pending_action::autoexec_path: {
            const auto rc = retro_eka2l1_install_app(st.launch_arg.c_str());
            if (rc != RETRO_EKA2L1_INSTALL_OK) {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] install_app failed (%d) for %s\n",
                    rc, st.launch_arg.c_str());
                break;
            }
            const std::uint32_t uid = find_app_uid_after_install(st, 0);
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
            const auto rc = retro_eka2l1_install_ngage_game(st.launch_arg.c_str());
            if (rc != RETRO_EKA2L1_INSTALL_OK) {
                EKA2L1_LR_LOG(RETRO_LOG_ERROR,
                    "[eka2l1-lr] install_ngage_game failed (%d) for %s\n",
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
    stop_os_thread();
    std::lock_guard<std::mutex> guard(st.lock);
    if (st.graphics_driver) {
        st.graphics_driver->abort();
    }
    st.window.reset();
    st.audio_driver.reset();
    st.sensor_driver.reset();
    st.symsys.reset();
    st.app_settings.reset();
    st.graphics_driver.reset();
    st.game_loaded     = false;
    st.stage_two_done  = false;
    st.gl_ready        = false;
    st.first_frame     = true;
    st.extension_session_owned = false;
    st.extension_session_refs  = 0;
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
    if (st.symsys) {
        st.symsys->reset();
    }
}

RETRO_API void retro_run(void) {
    auto &st = state();
    static std::uint64_t run_serial = 0;
    const std::uint64_t frame = ++run_serial;

    EKA2L1_LR_TRACE("retro_run #%llu enter", static_cast<unsigned long long>(frame));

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

    if (st.game_loaded && st.gl_ready && !st.stage_two_done) {
        EKA2L1_LR_TRACE("retro_run #%llu: engine_stage_two", static_cast<unsigned long long>(frame));
        if (engine_stage_two(st)) {
            EKA2L1_LR_TRACE("retro_run #%llu: execute_pending_action", static_cast<unsigned long long>(frame));
            execute_pending_action(st);
            EKA2L1_LR_TRACE("retro_run #%llu: execute_pending_action done", static_cast<unsigned long long>(frame));
        } else {
            EKA2L1_LR_TRACE("retro_run #%llu: engine_stage_two FAILED", static_cast<unsigned long long>(frame));
        }
    }

    EKA2L1_LR_TRACE("retro_run #%llu: poll_input", static_cast<unsigned long long>(frame));

    poll_input();

    // Single-thread model: run Symbian on the libretro thread with inline GL
    // dispatch so sync ITC commands (create_bitmap, etc.) never deadlock.
    if (st.stage_two_done && st.graphics_driver) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(true);
    }

    if (st.stage_two_done && st.symsys) {
        // Audio thread pull may have fired MMF more_buffer; service PCM writes
        // before and after CPU emulation (Android runs these paths in parallel).
        if (st.audio_driver && st.audio_driver->consume_symbian_pump_request()) {
            run_symbian_audio_pump(st, 2);
        }
        EKA2L1_LR_TRACE("retro_run #%llu: symbian frame", static_cast<unsigned long long>(frame));
        run_symbian_frame(st);
        if (st.audio_driver && st.audio_driver->consume_symbian_pump_request()) {
            run_symbian_audio_pump(st, 3);
        }
    }

    EKA2L1_LR_TRACE("retro_run #%llu: render_frame", static_cast<unsigned long long>(frame));
    render_frame();

    if (st.stage_two_done && st.graphics_driver) {
        eka2l1::drivers::ogl_graphics_driver::libretro_gl_set_immediate_submit(false);
    }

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

    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info *, size_t) {
    return false;
}

RETRO_API void retro_unload_game(void) {
    auto &st = state();
    unregister_screen_present_callbacks();
    stop_os_thread();
    std::lock_guard<std::mutex> guard(st.lock);
    if (st.symsys) {
        st.symsys->request_exit();
        st.symsys->set_graphics_driver(nullptr);
        st.symsys->set_audio_driver(nullptr);
    }
    if (st.graphics_driver) {
        st.graphics_driver->abort();
    }
    st.window.reset();
    st.audio_driver.reset();
    st.sensor_driver.reset();
    st.symsys.reset();
    st.app_settings.reset();
    st.graphics_driver.reset();
    st.config = nullptr;
    st.game_loaded = false;
    st.stage_two_done = false;
    st.gl_ready = false;
    st.first_frame = true;
    st.extension_session_owned = false;
    st.extension_session_refs = 0;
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
