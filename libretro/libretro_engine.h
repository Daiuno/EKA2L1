// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "libretro_internal.h"

#include <mutex>
#include <string>

namespace eka2l1::kernel {
class process;
class thread;
}

namespace eka2l1::libretro {

// Stage one: config + system + mount C/D/E + kernel startup.
// When `allow_empty_devices` is true (extension-only bootstrap), a missing
// devices.yml is not fatal — symsys is left up without startup/mount so
// retro_eka2l1_install_rom_ex can populate firmware on first use.
bool engine_stage_one(core_state &st, bool allow_empty_devices = false);

// Publish LuaJIT FFI symbols before any compat scripts load (iOS libretro).
void prepare_scripting_ffi();
// Drop the extra RTLD_GLOBAL self-dlopen taken by prepare_scripting_ffi().
void release_scripting_ffi();

// Stage two: mount Z:, package registries, optional runtime threads.
// When `extension_only` is true (ManicEmu management APIs), skip audio/OS
// threads. The session stays up across extension calls until shutdown.
bool engine_stage_two(core_state &st, bool extension_only = false);

// Tear down an extension-owned session (not used when game_loaded is true).
void engine_teardown_extension_session(core_state &st);

// request_exit() requires startup(); no-op when stage one stopped early.
void engine_request_exit_if_started(core_state &st);

// Drop OS/audio runtime workers after a crash detach or before retro_load_game
// when retro_unload_game was skipped. Clears stage_two_done so stage two can
// run again.
void engine_drop_runtime_workers(core_state &st);

// Tear down a stale symsys/session when reloading after guest-crash SHUTDOWN
// without retro_unload_game. Preserves system_dir/save_dir.
void engine_reset_stale_session_for_reload(core_state &st);

// Stop Symbian OS thread and request engine exit. Safe without st.lock.
// stop_os_thread() aborts/pumps GL before join — see prepare_graphics_shutdown_for_os_join.
void engine_prepare_shutdown_threads(core_state &st);

// Tear down engine + module globals. Call engine_prepare_shutdown_threads()
// first, then invoke under st.lock.
void engine_shutdown_game_session(core_state &st);

enum extension_engine_need : std::uint32_t {
    ENGINE_NEED_NONE       = 0,
    ENGINE_NEED_STAGE_ONE  = 1 << 0,
    ENGINE_NEED_STAGE_TWO  = 1 << 1,
};

// Ensures the engine is up to the requested stage. Returns false on failure.
bool extension_ensure_engine(core_state &st, std::uint32_t need);

// Decrements the extension-session refcount. Does not tear the management
// session down — that happens on retro_deinit / shutdown_engine / load_game.
void extension_release_engine(core_state &st);

// Tear down a management-only session. No-op when a game session is loaded.
void extension_shutdown_idle_engine();

// Launch an installed app when retro_load_game already owns the session.
// Does not take core_state::lock (safe from retro_run on the main thread).
bool launch_app_in_session(std::uint32_t uid);

// Guest-app lifecycle (Symbian process exit / thread kill → frontend shutdown).
void mark_guest_app_launched(std::uint32_t uid);
void notify_guest_app_process_exit(eka2l1::kernel::process *pr);
void notify_guest_thread_killed(eka2l1::kernel::thread *thread,
    const std::string &category, std::int32_t reason);
// Returns true when guest crash was handled this frame (frontend should close UI).
bool poll_pending_environment_shutdown();

// RAII wrapper used by every retro_eka2l1_* entry that touches the engine.
class extension_engine_guard {
public:
    explicit extension_engine_guard(std::uint32_t need)
        : st_(state())
        , lock_(st_.lock)
        , ok_(extension_ensure_engine(st_, need)) {}

    ~extension_engine_guard() {
        if (ok_) {
            extension_release_engine(st_);
        }
    }

    extension_engine_guard(const extension_engine_guard &) = delete;
    extension_engine_guard &operator=(const extension_engine_guard &) = delete;

    bool ok() const { return ok_; }

private:
    core_state &st_;
    std::lock_guard<std::mutex> lock_;
    bool ok_;
};

} // namespace eka2l1::libretro
