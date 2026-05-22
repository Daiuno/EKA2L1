// SPDX-License-Identifier: GPL-3.0-or-later
#include "libretro_audio.h"
#include "libretro_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace eka2l1::libretro {

namespace {

static constexpr std::uint32_t kOutputSampleRate = 44100;
static constexpr unsigned      kVideoFps         = 60;
static constexpr std::size_t     kOutputChannels = 2;
// One libretro video frame at 60 Hz → 735 stereo frames at 44.1 kHz.
static constexpr std::size_t kOutputFramesPerPump =
    kOutputSampleRate / kVideoFps;

class libretro_output_stream final : public eka2l1::drivers::audio_output_stream {
public:
    libretro_output_stream(eka2l1::drivers::audio_driver *drv,
                           std::uint32_t sample_rate, std::uint8_t channels,
                           eka2l1::drivers::data_callback cb)
        : eka2l1::drivers::audio_output_stream(drv, sample_rate, channels)
        , cb_(std::move(cb)) {}

    bool start() override { playing_ = true;  return true; }
    bool stop()  override { playing_ = false; return true; }
    void pause() override { playing_ = false; }

    bool is_playing() override { return playing_; }
    bool is_pausing() override { return !playing_; }

    bool set_volume(const float v) override { volume_ = v; return true; }
    float get_volume() const override        { return volume_; }

    bool current_frame_position(std::uint64_t *pos) override {
        if (pos) *pos = frames_played_;
        return true;
    }

    // Pull PCM from the Symbian-side producer at this stream's native rate.
    std::size_t produce(std::int16_t *dest, std::size_t max_frames) {
        if (!playing_ || !cb_ || max_frames == 0) {
            return 0;
        }
        const std::size_t got = cb_(dest, max_frames);
        frames_played_ += got;
        if (volume_ != 1.0f) {
            const float v = volume_;
            const std::size_t samples = got * get_channels();
            for (std::size_t i = 0; i < samples; ++i) {
                const int s = static_cast<int>(dest[i] * v);
                dest[i] = static_cast<std::int16_t>(std::clamp(s, -32768, 32767));
            }
        }
        return got;
    }

    // Fractional accumulator for rate-matched pulls (cubeb does this in real-time).
    double pump_phase_ = 0.0;

private:
    eka2l1::drivers::data_callback cb_;
    std::atomic_bool playing_{false};
    std::atomic<std::uint64_t> frames_played_{0};
    float volume_ = 1.0f;
};

class null_input_stream final : public eka2l1::drivers::audio_input_stream {
public:
    null_input_stream(eka2l1::drivers::audio_driver *drv,
                       std::uint32_t sr, std::uint8_t ch)
        : eka2l1::drivers::audio_input_stream(drv, sr, ch) {}
    bool start() override { return true; }
    bool stop()  override { return true; }
    bool is_recording() override { return false; }
    bool current_frame_position(std::uint64_t *pos) override {
        if (pos) *pos = 0;
        return true;
    }
};

static std::int16_t read_src_sample(const std::int16_t *src,
    const std::size_t src_frames, const std::uint8_t src_ch,
    const std::size_t frame_idx, const unsigned out_ch) {
    if (frame_idx >= src_frames) {
        return 0;
    }
    if (src_ch == 1) {
        return src[frame_idx];
    }
    return src[frame_idx * src_ch + std::min(out_ch, static_cast<unsigned>(src_ch - 1))];
}

static void mix_resampled_stream(libretro_output_stream *stream,
    std::int16_t *out_buf, std::int16_t *native_buf, const std::size_t native_cap_samples) {
    const std::uint32_t src_rate = stream->get_sample_rate();
    const std::uint8_t src_ch = stream->get_channels();

    if (src_rate == 0 || src_ch == 0) {
        return;
    }

    // How many native-rate frames does this 1/60 s tick consume?
    stream->pump_phase_ += static_cast<double>(kOutputFramesPerPump) *
        static_cast<double>(src_rate) / static_cast<double>(kOutputSampleRate);
    const std::size_t native_pull = static_cast<std::size_t>(stream->pump_phase_);
    stream->pump_phase_ -= static_cast<double>(native_pull);

    if (native_pull == 0) {
        return;
    }

    const std::size_t need_samples = native_pull * src_ch;
    if (need_samples > native_cap_samples) {
        return;
    }

    const std::size_t got = stream->produce(native_buf, native_pull);
    if (got == 0) {
        return;
    }

    for (std::size_t out_frame = 0; out_frame < kOutputFramesPerPump; ++out_frame) {
        const double src_pos = static_cast<double>(out_frame) *
            static_cast<double>(src_rate) / static_cast<double>(kOutputSampleRate);
        const std::size_t idx = static_cast<std::size_t>(src_pos);
        const double frac = src_pos - static_cast<double>(idx);

        for (unsigned ch = 0; ch < kOutputChannels; ++ch) {
            const std::int16_t s0 = read_src_sample(native_buf, got, src_ch, idx, ch);
            const std::int16_t s1 = read_src_sample(native_buf, got, src_ch, idx + 1, ch);
            const int interp = static_cast<int>(std::lround(
                static_cast<double>(s0) + frac * static_cast<double>(s1 - s0)));

            const std::size_t out_idx = out_frame * kOutputChannels + ch;
            const int mixed = static_cast<int>(out_buf[out_idx]) + interp;
            out_buf[out_idx] = static_cast<std::int16_t>(
                std::clamp(mixed, -32768, 32767));
        }
    }
}

} // namespace

struct libretro_audio_state {
    std::mutex                       lock;
    std::vector<libretro_output_stream *> streams;
    std::vector<std::int16_t>        mix_buf;
    std::vector<std::int16_t>        native_buf;
};

static libretro_audio_state g_audio_state;

libretro_audio_driver::libretro_audio_driver(std::uint32_t initial_master_volume,
                                              eka2l1::drivers::player_type preferred_midi)
    : eka2l1::drivers::audio_driver(initial_master_volume, preferred_midi) {
    g_audio_state.mix_buf.resize(kOutputFramesPerPump * kOutputChannels);
    // Symbian MMF defaults to 8 kHz; allow headroom for 48 kHz streams.
    g_audio_state.native_buf.resize(4096 * 2);
}

libretro_audio_driver::~libretro_audio_driver() {
    std::lock_guard<std::mutex> guard(g_audio_state.lock);
    g_audio_state.streams.clear();
}

std::unique_ptr<eka2l1::drivers::audio_output_stream>
libretro_audio_driver::new_output_stream(std::uint32_t sample_rate,
                                         std::uint8_t channels,
                                         eka2l1::drivers::data_callback callback) {
    auto stream = std::make_unique<libretro_output_stream>(this, sample_rate,
                                                            channels, std::move(callback));
    {
        std::lock_guard<std::mutex> guard(g_audio_state.lock);
        g_audio_state.streams.push_back(stream.get());
    }
    return stream;
}

std::unique_ptr<eka2l1::drivers::audio_input_stream>
libretro_audio_driver::new_input_stream(std::uint32_t sample_rate,
                                        std::uint8_t channels,
                                        eka2l1::drivers::data_callback /*cb*/) {
    return std::make_unique<null_input_stream>(this, sample_rate, channels);
}

void libretro_audio_driver::pump() {
    if (!audio_batch_cb) {
        return;
    }

    auto &buf = g_audio_state.mix_buf;
    std::fill(buf.begin(), buf.end(), 0);

    std::vector<libretro_output_stream *> active;
    {
        std::lock_guard<std::mutex> guard(g_audio_state.lock);
        active = g_audio_state.streams;
    }

    auto &native = g_audio_state.native_buf;
    const std::size_t native_cap = native.size();

    for (auto *s : active) {
        if (!s || !s->is_playing()) {
            continue;
        }
        const std::uint8_t ch = s->get_channels();
        const std::uint32_t sr = s->get_sample_rate();
        if (sr == 0 || ch == 0) {
            continue;
        }
        const double phase_add = static_cast<double>(kOutputFramesPerPump) *
            static_cast<double>(sr) / static_cast<double>(kOutputSampleRate);
        const std::size_t estimated_pull = static_cast<std::size_t>(
            s->pump_phase_ + phase_add) + 1;
        const std::size_t need = estimated_pull * ch;
        if (need > native.size()) {
            native.resize(need);
        }
        mix_resampled_stream(s, buf.data(), native.data(), native.size());
    }

    audio_batch_cb(buf.data(), kOutputFramesPerPump);
}

} // namespace eka2l1::libretro
