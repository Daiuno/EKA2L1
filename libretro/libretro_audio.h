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

    // Set by the audio thread when MMF SFX streams need symsys->loop() on the
    // libretro main thread. retro_run consumes this via consume_symbian_pump_request().
    bool consume_symbian_pump_request();

private:
    void audio_thread_main();
    void run_audio_chunk(std::size_t frames);

    std::thread       audio_thread_;
    std::atomic<bool> audio_running_{false};
    std::atomic<bool> symbian_pump_needed_{false};
};

} // namespace eka2l1::libretro
