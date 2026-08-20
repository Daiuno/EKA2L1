// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <drivers/audio/audio.h>
#include <drivers/audio/stream.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace eka2l1 {
class system;
}

namespace eka2l1::libretro {

class libretro_audio_driver final : public eka2l1::drivers::audio_driver {
public:
    explicit libretro_audio_driver(std::uint32_t initial_master_volume = 100,
                                   eka2l1::drivers::player_type preferred_midi =
                                       eka2l1::drivers::player_type_tsf);
    ~libretro_audio_driver() override;

    std::unique_ptr<eka2l1::drivers::audio_output_stream> new_output_stream(
        std::uint32_t sample_rate, std::uint8_t channels,
        eka2l1::drivers::data_callback callback) override;

    std::unique_ptr<eka2l1::drivers::audio_input_stream> new_input_stream(
        std::uint32_t sample_rate, std::uint8_t channels,
        eka2l1::drivers::data_callback callback) override;

    std::uint32_t native_sample_rate() override { return 44100; }

    // Legacy hooks — audio thread owns pull/mix/submit now (no-ops on main thread).
    void service_carry();
    void service_pending_pcm();
    bool sfx_needs_symbian_tick() const;
    unsigned service_interval_hint();
    void pump();

    // Stop pull callbacks before the Symbian OS thread is joined.
    void quiesce_for_shutdown();
    // Join the audio thread; detach only if it does not exit in time.
    void force_detach_for_shutdown();

private:
    void audio_thread_main();
    void run_audio_chunk(std::size_t frames);
    bool join_audio_thread(int timeout_ms);

    std::thread       audio_thread_;
    std::atomic<bool> audio_running_{false};
    std::atomic<bool> audio_thread_detached_{false};
    std::atomic<bool> audio_exited_{false};
};

// Drop module-global mixer state after the audio driver is gone.
void shutdown_libretro_audio_globals();

// Discard queued PCM/carry when emulation is paused or torn down.
void flush_libretro_audio_buffers();

// Stop audio pulls, then join the dedicated audio thread (detach last resort).
void quiesce_libretro_audio_for_shutdown();

// Join the dedicated audio thread; detach only on timeout.
void force_detach_libretro_audio_thread();

} // namespace eka2l1::libretro
