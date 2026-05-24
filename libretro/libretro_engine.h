// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "libretro_internal.h"

#include <mutex>

namespace eka2l1::libretro {

// Stage one: config + system + mount C/D/E + kernel startup.
bool engine_stage_one(core_state &st);

// Publish LuaJIT FFI symbols before any compat scripts load (iOS libretro).
void prepare_scripting_ffi();

// Stage two: mount Z:, audio/sensor stubs, package registries (no GL required).
bool engine_stage_two(core_state &st);

// Tear down an extension-owned session (not used when game_loaded is true).
void engine_teardown_extension_session(core_state &st);

enum extension_engine_need : std::uint32_t {
    ENGINE_NEED_NONE       = 0,
    ENGINE_NEED_STAGE_ONE  = 1 << 0,
    ENGINE_NEED_STAGE_TWO  = 1 << 1,
};

// Ensures the engine is up to the requested stage. Returns false on failure.
bool extension_ensure_engine(core_state &st, std::uint32_t need);

// Decrements the extension-session refcount; tears down if we own the session
// and no game is loaded.
void extension_release_engine(core_state &st);

// Launch an installed app when retro_load_game already owns the session.
// Does not take core_state::lock (safe from retro_run on the main thread).
bool launch_app_in_session(std::uint32_t uid);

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
