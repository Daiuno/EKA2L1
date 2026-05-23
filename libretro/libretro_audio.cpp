// SPDX-License-Identifier: GPL-3.0-or-later
//
// Libretro audio backend for EKA2L1.
//
// One libretro frame at 60 Hz = 735 stereo frames at 44.1 kHz. Symbian's MMF
// produces audio at arbitrary native rates (typically 8 kHz / 16 kHz mono),
// so we run a small per-stream rate converter and submit one fixed-size buffer
// per `retro_run` via `audio_batch_cb`.
//
// Earlier revisions of this file had four interacting bugs that together
// produced both background hiss and tail pops:
//
//   1. The global stream list held raw pointers but the stream destructor
//      never removed itself, so once Symbian tore a stream down `pump()` was
//      reading freed memory.
//
//   2. The resampler pulled `floor(N*step)` source frames but the linear
//      interpolator needed one extra (`idx+1`) frame as look-ahead. The last
//      few output frames of every pump therefore mixed against an
//      out-of-range read that returned literal `0`, producing a 60 Hz cliff
//      / buzz at every video frame boundary.
//
//   3. The fractional phase accumulated across pumps was never applied to
//      the interpolation read positions; each pump silently restarted
//      `src_pos` at 0, breaking sample continuity at every boundary.
//
//   4. When a stream stopped, the next-to-last pump still hit (2)+(3) above
//      and mixed an abrupt zero-cliff into the very last buffer it emitted,
//      audible as a tail pop.
//
// The current implementation keeps a per-stream "carry" buffer of unconsumed
// source samples plus a `[0,1)` fractional phase. Each pump pulls only the
// extra samples it actually needs, the interpolator always reads two valid
// samples (saturating to the last one on the rare producer underrun), and
// the global list is kept consistent under a single mutex held for the full
// duration of `pump()`.

#include "libretro_audio.h"
#include "libretro_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

namespace eka2l1::libretro {

namespace {

constexpr std::uint32_t kOutputSampleRate    = 44100;
constexpr unsigned      kVideoFps            = 60;
constexpr std::size_t   kOutputChannels      = 2;
// One libretro video frame at 60 Hz → 735 stereo frames at 44.1 kHz.
constexpr std::size_t   kOutputFramesPerPump = kOutputSampleRate / kVideoFps;

// Hard ceiling on per-stream carry: 0.5 s @ 48 kHz mono. Symbian rarely runs
// above 16 kHz so we never get close, but if a misbehaving producer keeps
// returning data faster than realtime we drop the oldest samples to avoid
// unbounded memory growth.
constexpr std::size_t   kMaxCarryFrames      = 24000;

class libretro_output_stream final : public eka2l1::drivers::audio_output_stream {
public:
    libretro_output_stream(eka2l1::drivers::audio_driver *drv,
                           std::uint32_t sample_rate, std::uint8_t channels,
                           eka2l1::drivers::data_callback cb)
        : eka2l1::drivers::audio_output_stream(drv, sample_rate, channels)
        , cb_(std::move(cb)) {
        // Reserve roughly one pump worth of source frames + interp lookahead.
        const std::uint8_t ch = channels ? channels : 1;
        const std::size_t reserve_frames =
            (sample_rate ? sample_rate : 8000U) / kVideoFps + 4U;
        carry_.reserve(reserve_frames * ch);
    }

    ~libretro_output_stream() override; // out-of-line: needs g_audio_state

    bool start() override {
        playing_.store(true, std::memory_order_release);
        return true;
    }

    bool stop() override {
        // The producer's data_callback (dsp_output_stream_shared) keeps
        // returning silence after stop, so we deliberately leave `carry_`
        // alone here; touching it would race with `pump()` running on the
        // libretro thread. We only flip the flag — `pump()` already skips
        // streams that aren't playing.
        playing_.store(false, std::memory_order_release);
        return true;
    }

    void pause() override { playing_.store(false, std::memory_order_release); }

    bool is_playing() override {
        return playing_.load(std::memory_order_acquire);
    }
    bool is_pausing() override {
        return !playing_.load(std::memory_order_acquire);
    }

    bool set_volume(const float v) override {
        // Producer side passes [0, 1] (dsp_output_stream_shared divides by 10);
        // a few internal users may set values outside that, so just store.
        volume_.store(v, std::memory_order_relaxed);
        return true;
    }

    float get_volume() const override {
        return volume_.load(std::memory_order_relaxed);
    }

    bool current_frame_position(std::uint64_t *pos) override {
        if (pos) {
            *pos = frames_consumed_.load(std::memory_order_relaxed);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // Resampler state. All access is serialised by `g_audio_state.lock`.
    // ------------------------------------------------------------------

    // Source frames awaiting consumption. Layout: interleaved S16, channel
    // count == get_channels().
    std::vector<std::int16_t> carry_;
    std::size_t               carry_frames_ = 0;

    // Fractional source position of the *next* output sample, expressed as
    // an offset into `carry_`. Always in [0, 1).
    double frac_pos_ = 0.0;

    // Last produced source frame, kept so we can saturate cleanly on the
    // rare producer underrun without dropping to literal silence.
    std::int16_t last_frame_[2] = {0, 0};
    bool         has_last_frame_ = false;

    // Append `n_frames` source frames to the end of `carry_` by invoking the
    // producer callback. Returns the number of frames actually written.
    std::size_t pull(std::size_t n_frames) {
        if (n_frames == 0 || !cb_) {
            return 0;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return 0;
        }

        // Bound carry growth in case the producer ever runs ahead of us.
        if (carry_frames_ + n_frames > kMaxCarryFrames) {
            const std::size_t excess =
                (carry_frames_ + n_frames) - kMaxCarryFrames;
            const std::size_t drop = std::min(excess, carry_frames_);
            if (drop > 0) {
                carry_.erase(carry_.begin(),
                             carry_.begin() + drop * ch);
                carry_frames_ -= drop;
            }
        }

        const std::size_t old_samples = carry_.size();
        carry_.resize(old_samples + n_frames * ch);
        const std::size_t got =
            cb_(carry_.data() + old_samples, n_frames);

        // dsp_output_stream_shared zero-pads internally and returns
        // `n_frames`, but be defensive against alternate producers.
        if (got < n_frames) {
            carry_.resize(old_samples + got * ch);
        }
        carry_frames_ += got;
        frames_consumed_.fetch_add(got, std::memory_order_relaxed);

        if (got > 0 && has_last_frame_ == false) {
            has_last_frame_ = true;
        }
        return got;
    }

    // Drop `n` consumed source frames from the front of `carry_`.
    void drop(std::size_t n) {
        if (n == 0) {
            return;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            carry_.clear();
            carry_frames_ = 0;
            return;
        }

        const std::size_t to_drop = std::min(n, carry_frames_);
        if (to_drop == 0) {
            return;
        }

        // Snapshot the last sample we're about to discard so the
        // resampler can saturate to it on a future underrun.
        const std::int16_t *last_dropped =
            carry_.data() + (to_drop - 1) * ch;
        const unsigned save_ch = std::min<unsigned>(ch, 2);
        for (unsigned c = 0; c < save_ch; ++c) {
            last_frame_[c] = last_dropped[c];
        }
        if (save_ch == 1) {
            last_frame_[1] = last_frame_[0];
        }
        has_last_frame_ = true;

        carry_.erase(carry_.begin(), carry_.begin() + to_drop * ch);
        carry_frames_ -= to_drop;
    }

private:
    eka2l1::drivers::data_callback cb_;
    std::atomic_bool                playing_{false};
    std::atomic<std::uint64_t>      frames_consumed_{0};
    std::atomic<float>              volume_{1.0f};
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

// Fetch the sample for a single output channel from a source frame. Mono
// sources are duplicated to both output channels; stereo sources clamp the
// requested channel index to a valid one.
inline std::int32_t fetch_channel(const std::int16_t *frame_ptr,
                                  std::uint8_t        src_ch,
                                  unsigned            out_ch) {
    if (src_ch <= 1) {
        return frame_ptr[0];
    }
    const unsigned c = std::min<unsigned>(out_ch, src_ch - 1U);
    return frame_ptr[c];
}

} // namespace

// ---------------------------------------------------------------------------
// Driver-wide state
// ---------------------------------------------------------------------------

struct libretro_audio_state {
    std::mutex                            lock;
    std::vector<libretro_output_stream *> streams;
    // 32-bit accumulator: with int16 source samples and at most a few dozen
    // simultaneous streams there's no chance of overflow until the final
    // saturation step.
    std::vector<std::int32_t>             mix_buf;
    // Final S16 buffer handed to the frontend.
    std::vector<std::int16_t>             out_buf;
};

static libretro_audio_state g_audio_state;

// libretro_output_stream::~libretro_output_stream is defined here so it can
// touch `g_audio_state` without leaking the type through the header.
libretro_output_stream::~libretro_output_stream() {
    std::lock_guard<std::mutex> guard(g_audio_state.lock);
    auto &v = g_audio_state.streams;
    v.erase(std::remove(v.begin(), v.end(), this), v.end());
}

libretro_audio_driver::libretro_audio_driver(std::uint32_t initial_master_volume,
                                             eka2l1::drivers::player_type preferred_midi)
    : eka2l1::drivers::audio_driver(initial_master_volume, preferred_midi) {
    g_audio_state.mix_buf.assign(kOutputFramesPerPump * kOutputChannels, 0);
    g_audio_state.out_buf.assign(kOutputFramesPerPump * kOutputChannels, 0);
}

libretro_audio_driver::~libretro_audio_driver() {
    std::lock_guard<std::mutex> guard(g_audio_state.lock);
    g_audio_state.streams.clear();
}

std::unique_ptr<eka2l1::drivers::audio_output_stream>
libretro_audio_driver::new_output_stream(std::uint32_t sample_rate,
                                         std::uint8_t channels,
                                         eka2l1::drivers::data_callback callback) {
    auto stream = std::make_unique<libretro_output_stream>(
        this, sample_rate, channels, std::move(callback));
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

// Resample, mix and submit one libretro frame's worth of audio.
void libretro_audio_driver::pump() {
    if (!audio_batch_cb) {
        return;
    }

    // Hold the lock for the full pump: it serialises against new stream
    // creation, stream destruction, and any other code that touches
    // g_audio_state. The body is short (well under one ms in practice) so
    // contention is a non-issue.
    std::lock_guard<std::mutex> guard(g_audio_state.lock);

    auto &mix = g_audio_state.mix_buf;
    auto &out = g_audio_state.out_buf;
    std::fill(mix.begin(), mix.end(), 0);

    const float master_v =
        static_cast<float>(master_volume()) / 100.0f;

    for (auto *s : g_audio_state.streams) {
        if (!s || !s->is_playing()) {
            continue;
        }
        const std::uint8_t  src_ch   = s->get_channels();
        const std::uint32_t src_rate = s->get_sample_rate();
        if (src_ch == 0 || src_rate == 0) {
            continue;
        }

        const double step =
            static_cast<double>(src_rate) /
            static_cast<double>(kOutputSampleRate);

        // Source position of the LAST output sample in this pump.
        const double last_src_pos =
            s->frac_pos_ +
            static_cast<double>(kOutputFramesPerPump - 1) * step;

        // Linear interpolation reads samples [idx, idx+1] for every
        // output frame, so we need indices 0 .. floor(last_src_pos)+1.
        // That's floor(last_src_pos)+2 source frames in total.
        const std::size_t needed_total =
            static_cast<std::size_t>(std::floor(last_src_pos)) + 2U;

        if (s->carry_frames_ < needed_total) {
            s->pull(needed_total - s->carry_frames_);
        }

        if (s->carry_frames_ == 0) {
            // Producer is genuinely silent and we have nothing carried
            // from a prior pump. Don't mix — but DO advance the phase
            // so the stream stays time-aligned when audio resumes.
            const double end_pos =
                s->frac_pos_ +
                static_cast<double>(kOutputFramesPerPump) * step;
            s->frac_pos_ = end_pos - std::floor(end_pos);
            continue;
        }

        const float vol_f = s->get_volume() * master_v;

        const std::int16_t *carry = s->carry_.data();
        const std::size_t   nframes = s->carry_frames_;

        for (std::size_t i = 0; i < kOutputFramesPerPump; ++i) {
            const double src_pos =
                s->frac_pos_ + static_cast<double>(i) * step;
            std::size_t  idx  = static_cast<std::size_t>(src_pos);
            const double frac = src_pos - static_cast<double>(idx);
            std::size_t  idx1 = idx + 1U;

            // Saturate to the last valid source frame instead of
            // dropping to zero. This is the safety net — when the
            // producer keeps up we never hit it, but if it ever returns
            // short the worst we get is a held sample (DC offset over
            // a couple of milliseconds), not a click.
            if (idx >= nframes) {
                idx = nframes - 1U;
            }
            if (idx1 >= nframes) {
                idx1 = nframes - 1U;
            }

            const std::int16_t *fr0 = carry + idx  * src_ch;
            const std::int16_t *fr1 = carry + idx1 * src_ch;

            for (unsigned ch = 0; ch < kOutputChannels; ++ch) {
                const std::int32_t s0 = fetch_channel(fr0, src_ch, ch);
                const std::int32_t s1 = fetch_channel(fr1, src_ch, ch);
                const double interp =
                    static_cast<double>(s0) +
                    frac * static_cast<double>(s1 - s0);
                const std::int32_t scaled = static_cast<std::int32_t>(
                    std::lround(interp * static_cast<double>(vol_f)));
                mix[i * kOutputChannels + ch] += scaled;
            }
        }

        // Advance phase and discard fully-consumed source frames.
        const double end_pos =
            s->frac_pos_ +
            static_cast<double>(kOutputFramesPerPump) * step;
        const std::size_t consumed =
            static_cast<std::size_t>(std::floor(end_pos));
        s->frac_pos_ = end_pos - static_cast<double>(consumed);
        if (consumed > 0) {
            s->drop(consumed);
        }
    }

    // Final saturation to S16.
    for (std::size_t i = 0; i < mix.size(); ++i) {
        out[i] = static_cast<std::int16_t>(
            std::clamp(mix[i],
                       static_cast<std::int32_t>(-32768),
                       static_cast<std::int32_t>( 32767)));
    }

    audio_batch_cb(out.data(), kOutputFramesPerPump);
}

} // namespace eka2l1::libretro
