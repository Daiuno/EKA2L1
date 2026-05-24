// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <drivers/audio/audio.h>
#include <drivers/audio/stream.h>

#include <cstdint>
#include <memory>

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

    // Lightweight MMF pull — safe between symsys->loop() ticks (no submit).
    void service_carry();

    // More streams → more frequent service_carry during symsys loops (3–6).
    unsigned service_interval_hint();

    // Wall-clock playback: resample producer PCM into an internal float queue,
    // then submit 44.1 kHz audio based on real elapsed time (not video fps).
    // Does not call symsys->loop() — emulation already ran in retro_run.
    void pump();
};

} // namespace eka2l1::libretro
