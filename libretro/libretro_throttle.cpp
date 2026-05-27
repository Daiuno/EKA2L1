// SPDX-License-Identifier: GPL-3.0-or-later
//
// Maps RetroArch pause state to EKA2L1 worker threads (OS + audio).
//
// retro_run() polls GET_THROTTLE_STATE for explicit pause. When RetroArch stops
// calling retro_run(), worker threads detect a stale run heartbeat and idle.

#include "libretro_throttle.h"
#include "libretro_internal.h"

#include <atomic>
#include <chrono>

namespace eka2l1::libretro {

namespace {

constexpr auto kRunHeartbeatPause = std::chrono::milliseconds(250);

std::atomic<bool>          g_runloop_paused{false};
std::atomic<std::uint64_t> g_last_run_ns{0};
std::atomic<bool>          g_session_active{false};

std::uint64_t monotonic_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void store_run_heartbeat() {
    g_last_run_ns.store(monotonic_ns(), std::memory_order_release);
    g_session_active.store(true, std::memory_order_release);
}

bool heartbeat_implies_paused() {
    if (!g_session_active.load(std::memory_order_acquire)) {
        return false;
    }
    const std::uint64_t last = g_last_run_ns.load(std::memory_order_acquire);
    if (last == 0) {
        return false;
    }
    const std::uint64_t now = monotonic_ns();
    return (now - last) > static_cast<std::uint64_t>(kRunHeartbeatPause.count()) * 1000000ULL;
}

bool throttle_implies_paused(const retro_throttle_state &t) {
    return (t.mode == RETRO_THROTTLE_FRAME_STEPPING && t.rate == 0.0f) ||
           t.mode == RETRO_THROTTLE_REWINDING;
}

} // namespace

void sync_throttle_from_runloop() {
    store_run_heartbeat();

    bool paused = false;
    if (env_cb) {
        struct retro_throttle_state throttle{};
        if (env_cb(RETRO_ENVIRONMENT_GET_THROTTLE_STATE, &throttle)) {
            paused = throttle_implies_paused(throttle);
        }
    }

    g_runloop_paused.store(paused, std::memory_order_release);
}

void touch_run_heartbeat() {
    store_run_heartbeat();
}

void reset_emulation_throttle() {
    g_runloop_paused.store(false, std::memory_order_release);
    g_last_run_ns.store(0, std::memory_order_release);
    g_session_active.store(false, std::memory_order_release);
}

bool emulation_is_paused() {
    if (g_runloop_paused.load(std::memory_order_acquire)) {
        return true;
    }
    return heartbeat_implies_paused();
}

} // namespace eka2l1::libretro
