// SPDX-License-Identifier: GPL-3.0-or-later
//
// EKA2L1 libretro audio — wall-clock playback engine.
//
// Design goals (audio-first, not video-locked):
//   • Playback rate follows REAL TIME (44100 Hz × Δt), so audio stays at correct
//     speed even when retro_run / Symbian emulation runs slower than 60 fps.
//   • Production (MMF pull + resample) fills a float PCM queue each frame.
//   • Consumption drains the queue by wall-clock; shortages become silence, not
//     slow-motion or sample-hold stutter.
//   • Mixing uses float headroom → tanh soft-clip → DC blocker → int16, which
//     eliminates the hard-clip crackle from multi-stream MMF summing.

#include "libretro_audio.h"
#include "libretro_internal.h"

#include <drivers/audio/backend/baeplat_impl.h>
#include <drivers/audio/libretro_stream_tag.h>

#include <common/log.h>
#include <system/epoc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

namespace {
thread_local const char *g_next_output_stream_source = "unknown";
} // namespace

namespace eka2l1::drivers::detail {
void tag_next_output_stream(const char *source) {
    g_next_output_stream_source =
        (source && source[0] != '\0') ? source : "unknown";
}
} // namespace eka2l1::drivers::detail

namespace eka2l1::libretro {

namespace {

constexpr std::uint32_t kOutRate     = 44100;
constexpr std::size_t   kChannels    = 2;
constexpr unsigned      kVideoFps  = 60;

constexpr unsigned kMaxFillPasses      = 6;
constexpr unsigned kMaxPumpSteps       = 6;
constexpr std::size_t kMaxCarryFrames  = 24000;
constexpr unsigned kAudioDiagInterval  = 120; // ~2 s at 60 fps

static std::atomic<std::uint64_t> g_pump_serial{0};

// Max queued PCM before submit (~50 ms). Excess is dropped from the front (oldest).
constexpr std::size_t kPendingCapFrames =
    static_cast<std::size_t>(kOutRate) * 50U / 1000U;

// ---------------------------------------------------------------------------
// DSP helpers
// ---------------------------------------------------------------------------

struct dc_blocker {
    float x1 = 0.0f;
    float y1 = 0.0f;

    float process(const float x) {
        constexpr float kPole = 0.995f;
        const float y = x - x1 + kPole * y1;
        x1 = x;
        y1 = y;
        return y;
    }

    void reset() { x1 = y1 = 0.0f; }
};

inline float soft_saturate(const float x) {
    // tanh soft clip — no hard knee crackle on drum transients.
    return std::tanh(x * 0.85f);
}

inline float fetch_mono(const std::int16_t *frame, const std::uint8_t ch,
                        const unsigned out_ch) {
    if (ch <= 1) {
        return static_cast<float>(frame[0]) * (1.0f / 32768.0f);
    }
    const unsigned c = std::min<unsigned>(out_ch, ch - 1U);
    return static_cast<float>(frame[c]) * (1.0f / 32768.0f);
}

// ---------------------------------------------------------------------------
// Per-stream source buffer + resampler (pull-driven MMF)
// ---------------------------------------------------------------------------

class libretro_output_stream final : public eka2l1::drivers::audio_output_stream {
public:
    libretro_output_stream(eka2l1::drivers::audio_driver *drv,
                           std::uint32_t sample_rate, std::uint8_t channels,
                           eka2l1::drivers::data_callback cb,
                           const char *source_tag)
        : eka2l1::drivers::audio_output_stream(drv, sample_rate, channels)
        , cb_(std::move(cb))
        , source_tag_(source_tag ? source_tag : "unknown") {
        const std::uint8_t ch = channels ? channels : 1;
        carry_.reserve(
            ((sample_rate ? sample_rate : 8000U) / kVideoFps + 8U) * ch);
    }

    ~libretro_output_stream() override;

    bool start() override {
        pausing_.store(false, std::memory_order_release);
        playing_.store(true, std::memory_order_release);
        return true;
    }

    bool stop() override {
        playing_.store(false, std::memory_order_release);
        pausing_.store(false, std::memory_order_release);
        return true;
    }

    void pause() override {
        pausing_.store(true, std::memory_order_release);
        playing_.store(false, std::memory_order_release);
    }

    bool is_playing() override {
        return playing_.load(std::memory_order_acquire);
    }
    bool is_pausing() override {
        return pausing_.load(std::memory_order_acquire);
    }

    bool set_volume(const float v) override {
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

    const char *source_tag() const { return source_tag_; }

    std::vector<std::int16_t> carry_;
    std::size_t               carry_frames_ = 0;
    double                    frac_pos_     = 0.0;

    std::size_t pull_chunk() const {
        if (sample_rate == 0) {
            return 1;
        }
        return std::max<std::size_t>(
            1U, static_cast<std::size_t>(sample_rate) / kVideoFps);
    }

    // ~100 ms for 44.1 kHz BGM; ~40 ms for 16–22 kHz MMF SFX (short transients).
    std::size_t target_carry_frames() const {
        const std::size_t chunk = pull_chunk();
        if (sample_rate == 0) {
            return chunk * 6U;
        }
        const std::uint32_t cap_ms =
            (sample_rate <= 22050U) ? 40U : 100U;
        return std::max(chunk * 6U,
            static_cast<std::size_t>(sample_rate) * cap_ms / 1000U);
    }

    void shed_carry_latency() {
        const std::size_t target = target_carry_frames();
        if (carry_frames_ > target) {
            drop(carry_frames_ - target);
        }
    }

    std::int16_t carry_peak_abs() const {
        std::int16_t peak = 0;
        if (channels == 0 || carry_.empty()) {
            return 0;
        }
        const std::size_t samples =
            std::min(carry_.size(), carry_frames_ * channels);
        for (std::size_t i = 0; i < samples; ++i) {
            const int v = std::abs(static_cast<int>(carry_[i]));
            if (v > peak) {
                peak = static_cast<std::int16_t>(v);
            }
        }
        return peak;
    }

    void service_pull() {
        if (!playing_.load(std::memory_order_acquire) || !cb_) {
            return;
        }
        shed_carry_latency();
        const std::size_t target = target_carry_frames();
        if (carry_frames_ >= target) {
            return;
        }
        pull(std::min(pull_chunk(), target - carry_frames_));
    }

    std::size_t pull(const std::size_t n_frames_in) {
        if (n_frames_in == 0 || !cb_) {
            return 0;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return 0;
        }

        std::size_t n_frames = n_frames_in;

        if (carry_frames_ + n_frames > kMaxCarryFrames) {
            const std::size_t excess =
                (carry_frames_ + n_frames) - kMaxCarryFrames;
            const std::size_t drop_amt = std::min(excess, carry_frames_);
            if (drop_amt > 0) {
                drop(drop_amt);
            }
        }

        shed_carry_latency();
        const std::size_t target = target_carry_frames();
        if (carry_frames_ >= target) {
            return 0;
        }
        n_frames = std::min(n_frames, target - carry_frames_);
        if (n_frames == 0) {
            return 0;
        }

        const std::size_t old = carry_.size();
        carry_.resize(old + n_frames * ch);
        const std::size_t got = cb_(carry_.data() + old, n_frames);
        if (got == 0) {
            carry_.resize(old);
            return 0;
        }
        if (got < n_frames) {
            carry_.resize(old + got * ch);
        }
        carry_frames_ += got;
        frames_consumed_.fetch_add(got, std::memory_order_relaxed);
        return got;
    }

    void drop(const std::size_t n) {
        if (n == 0) {
            return;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            carry_.clear();
            carry_frames_ = 0;
            return;
        }
        const std::size_t d = std::min(n, carry_frames_);
        if (d == 0) {
            return;
        }
        carry_.erase(carry_.begin(),
                     carry_.begin() + static_cast<std::ptrdiff_t>(d * ch));
        carry_frames_ -= d;
        if (carry_frames_ < 2) {
            frac_pos_ = 0.0;
        }
    }

    std::size_t min_src_for_out(const std::size_t out_frames) const {
        if (channels == 0 || sample_rate == 0 || out_frames == 0) {
            return 0;
        }
        const double step =
            static_cast<double>(sample_rate) / static_cast<double>(kOutRate);
        const double last =
            frac_pos_ + static_cast<double>(out_frames - 1U) * step;
        return static_cast<std::size_t>(std::floor(last)) + 2U;
    }

    std::size_t peek_out_frames(const std::size_t max_out) const {
        if (!playing_.load(std::memory_order_acquire)) {
            return 0;
        }
        if (channels == 0 || sample_rate == 0 || carry_frames_ == 0) {
            return 0;
        }
        if (carry_frames_ == 1) {
            return std::min<std::size_t>(max_out, 1U);
        }
        const double step =
            static_cast<double>(sample_rate) / static_cast<double>(kOutRate);
        for (std::size_t i = 0; i < max_out; ++i) {
            const double pos = frac_pos_ + static_cast<double>(i) * step;
            if (static_cast<std::size_t>(pos) + 1U >= carry_frames_) {
                return i;
            }
        }
        return max_out;
    }

    void ensure_source(eka2l1::system *symsys, int &os_ticks,
                       const std::size_t min_src_frames) {
        if (!playing_.load(std::memory_order_acquire) || !cb_) {
            return;
        }
        if (carry_frames_ >= min_src_frames) {
            return;
        }
        const std::size_t chunk = pull_chunk();
        for (unsigned p = 0;
             p < kMaxFillPasses && carry_frames_ < min_src_frames; ++p) {
            const std::size_t before = carry_frames_;
            pull(std::min(min_src_frames - carry_frames_, chunk));
            if (carry_frames_ >= min_src_frames) {
                return;
            }
            if (symsys && os_ticks > 0 && carry_frames_ == before &&
                p + 1 < kMaxFillPasses) {
                symsys->loop();
                --os_ticks;
            }
        }
    }

    // Resample up to `max_out` stereo frames into `acc` (+=, interleaved float).
    std::size_t produce_into(std::vector<float> &acc, const std::size_t max_out,
                             const float gain) {
        if (!playing_.load(std::memory_order_acquire)) {
            return 0;
        }
        if (channels == 0 || sample_rate == 0 || carry_frames_ == 0) {
            return 0;
        }

        const std::uint8_t src_ch = channels;
        const double       step =
            static_cast<double>(sample_rate) / static_cast<double>(kOutRate);
        const float vol = get_volume() * gain;

        const std::int16_t *src   = carry_.data();
        const std::size_t   nsrc  = carry_frames_;

        std::size_t out = 0;
        for (std::size_t i = 0; i < max_out; ++i) {
            const double pos = frac_pos_ + static_cast<double>(i) * step;
            const std::size_t idx = static_cast<std::size_t>(pos);
            const std::size_t   di = i * kChannels;

            if (nsrc == 1) {
                const std::int16_t *f0 = src;
                for (unsigned c = 0; c < kChannels; ++c) {
                    acc[di + c] += fetch_mono(f0, src_ch, c) * vol;
                }
                ++out;
                continue;
            }

            const double      frac = pos - static_cast<double>(idx);
            const std::size_t idx1 = idx + 1U;
            if (idx1 >= nsrc) {
                break;
            }

            const std::int16_t *f0 = src + idx  * src_ch;
            const std::int16_t *f1 = src + idx1 * src_ch;

            for (unsigned c = 0; c < kChannels; ++c) {
                const float s0 = fetch_mono(f0, src_ch, c);
                const float s1 = fetch_mono(f1, src_ch, c);
                const float sample = (s0 + static_cast<float>(frac) * (s1 - s0)) * vol;
                acc[di + c] += sample;
            }
            ++out;
        }

        if (out == 0) {
            return 0;
        }

        const double end = frac_pos_ + static_cast<double>(out) * step;
        const std::size_t consumed = static_cast<std::size_t>(std::floor(end));
        frac_pos_ = end - static_cast<double>(consumed);
        if (consumed > 0) {
            drop(consumed);
        }
        return out;
    }

private:
    eka2l1::drivers::data_callback cb_;
    const char                     *source_tag_;
    std::atomic_bool                playing_{false};
    std::atomic_bool                pausing_{false};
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

// ---------------------------------------------------------------------------
// Engine state
// ---------------------------------------------------------------------------

struct audio_engine {
    std::mutex                            lock;
    std::vector<libretro_output_stream *> streams;
    std::vector<float>                    pending;   // interleaved stereo float
    std::vector<float>                    batch;     // temp mix buffer
    std::vector<std::int16_t>             out_pcm;
    dc_blocker                            dc_l;
    dc_blocker                            dc_r;
    std::chrono::steady_clock::time_point last_submit{};
    bool                                  clock_on = false;
};

static audio_engine g_eng;

std::size_t pending_frames() {
    return g_eng.pending.size() / kChannels;
}

void trim_pending_tail() {
    const std::size_t cap = kPendingCapFrames * kChannels;
    if (g_eng.pending.size() <= cap) {
        return;
    }
    // Drop oldest samples first so playback catches up to real time.
    const std::size_t drop = g_eng.pending.size() - cap;
    g_eng.pending.erase(
        g_eng.pending.begin(),
        g_eng.pending.begin() + static_cast<std::ptrdiff_t>(drop));
}

void shed_pending_latency(const std::size_t need_frames) {
    const std::size_t max_pending =
        std::max(need_frames, kPendingCapFrames);
    const std::size_t cur = pending_frames();
    if (cur <= max_pending) {
        return;
    }
    const std::size_t drop = cur - max_pending;
    g_eng.pending.erase(
        g_eng.pending.begin(),
        g_eng.pending.begin() +
            static_cast<std::ptrdiff_t>(drop * kChannels));
}

std::size_t count_playing() {
    std::size_t n = 0;
    for (auto *s : g_eng.streams) {
        if (s && s->is_playing()) {
            ++n;
        }
    }
    return n;
}

// Mix one aligned batch into pending.
// Starved streams (peek == 0) are skipped so combat SFX cannot mute BGM.
std::size_t produce_batch(const float master_v, const std::size_t max_out) {
    std::size_t batch_frames = max_out;
    std::size_t n_contrib    = 0;

    for (auto *s : g_eng.streams) {
        if (!s || !s->is_playing()) {
            continue;
        }
        const std::size_t peek = s->peek_out_frames(max_out);
        if (peek == 0) {
            continue;
        }
        batch_frames = std::min(batch_frames, peek);
        ++n_contrib;
    }
    if (n_contrib == 0 || batch_frames == 0) {
        return 0;
    }

    const float mix_gain =
        n_contrib > 1U
            ? 1.0f / std::sqrt(static_cast<float>(n_contrib))
            : 1.0f;

    g_eng.batch.assign(batch_frames * kChannels, 0.0f);
    for (auto *s : g_eng.streams) {
        if (!s || !s->is_playing()) {
            continue;
        }
        if (s->peek_out_frames(max_out) == 0) {
            continue;
        }
        s->produce_into(g_eng.batch, batch_frames, master_v * mix_gain);
    }

    const std::size_t old = g_eng.pending.size();
    g_eng.pending.resize(old + batch_frames * kChannels);
    for (std::size_t i = 0; i < batch_frames * kChannels; ++i) {
        g_eng.pending[old + i] = g_eng.batch[i];
    }
    return batch_frames;
}

std::size_t wallclock_frames_needed(const double dt_sec) {
    double dt = dt_sec;
    if (dt <= 0.0) {
        dt = 1.0 / static_cast<double>(kVideoFps);
    }
    dt = std::clamp(dt, 1.0 / 200.0, 0.120);
    return static_cast<std::size_t>(
        std::lround(static_cast<double>(kOutRate) * dt));
}

void finalize_and_submit(const std::size_t frames) {
    if (frames == 0 || !audio_batch_cb) {
        return;
    }

    g_eng.out_pcm.resize(frames * kChannels);
    for (std::size_t f = 0; f < frames; ++f) {
        float l = 0.0f;
        float r = 0.0f;
        if (f * kChannels + 1 < g_eng.pending.size()) {
            l = g_eng.pending[f * kChannels + 0];
            r = g_eng.pending[f * kChannels + 1];
        }
        l = g_eng.dc_l.process(soft_saturate(l));
        r = g_eng.dc_r.process(soft_saturate(r));
        g_eng.out_pcm[f * kChannels + 0] = static_cast<std::int16_t>(
            std::lround(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
        g_eng.out_pcm[f * kChannels + 1] = static_cast<std::int16_t>(
            std::lround(std::clamp(r, -1.0f, 1.0f) * 32767.0f));
    }

    audio_batch_cb(g_eng.out_pcm.data(), frames);

    const std::size_t drop = std::min(frames, pending_frames());
    if (drop > 0) {
        g_eng.pending.erase(
            g_eng.pending.begin(),
            g_eng.pending.begin() +
                static_cast<std::ptrdiff_t>(drop * kChannels));
    }
}

} // namespace

libretro_output_stream::~libretro_output_stream() {
    std::lock_guard<std::mutex> guard(g_eng.lock);
    auto &v = g_eng.streams;
    v.erase(std::remove(v.begin(), v.end(), this), v.end());
}

libretro_audio_driver::libretro_audio_driver(std::uint32_t initial_master_volume,
                                             eka2l1::drivers::player_type preferred_midi)
    : eka2l1::drivers::audio_driver(initial_master_volume, preferred_midi) {
    BAE_SetActiveAudioDriver(this);
    g_eng.pending.reserve(kPendingCapFrames * kChannels);
}

libretro_audio_driver::~libretro_audio_driver() {
    BAE_DriverDeactivated(this);
    std::lock_guard<std::mutex> guard(g_eng.lock);
    g_eng.streams.clear();
    g_eng.pending.clear();
}

std::unique_ptr<eka2l1::drivers::audio_output_stream>
libretro_audio_driver::new_output_stream(std::uint32_t sample_rate,
                                         std::uint8_t channels,
                                         eka2l1::drivers::data_callback callback) {
    const char *source = g_next_output_stream_source;
    g_next_output_stream_source = "unknown";

    auto stream = std::make_unique<libretro_output_stream>(
        this, sample_rate, channels, std::move(callback), source);
    LOG_WARN(DRIVER_AUD,
        "[eka2l1-lr-audio] new output stream {} Hz {} ch ptr={} src={} (total {})",
        sample_rate, static_cast<unsigned>(channels ? channels : 1),
        static_cast<const void *>(stream.get()), source,
        g_eng.streams.size() + 1);
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        g_eng.streams.push_back(stream.get());
    }
    return stream;
}

std::unique_ptr<eka2l1::drivers::audio_input_stream>
libretro_audio_driver::new_input_stream(std::uint32_t sample_rate,
                                        std::uint8_t channels,
                                        eka2l1::drivers::data_callback /*cb*/) {
    return std::make_unique<null_input_stream>(this, sample_rate, channels);
}

void libretro_audio_driver::service_carry() {
    std::vector<libretro_output_stream *> playing;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        playing.reserve(g_eng.streams.size());
        for (auto *s : g_eng.streams) {
            if (s && s->is_playing()) {
                playing.push_back(s);
            }
        }
    }
    for (auto *s : playing) {
        s->service_pull();
    }
}

unsigned libretro_audio_driver::service_interval_hint() {
    std::lock_guard<std::mutex> guard(g_eng.lock);
    const std::size_t n = count_playing();
    if (n >= 3U) {
        return 3U;
    }
    if (n >= 2U) {
        return 4U;
    }
    return 6U;
}

void libretro_audio_driver::pump() {
    if (!audio_batch_cb) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    double dt = 1.0 / static_cast<double>(kVideoFps);
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        if (g_eng.clock_on) {
            dt = std::chrono::duration<double>(now - g_eng.last_submit).count();
        } else {
            g_eng.clock_on = true;
        }
    }

    const std::size_t need_frames = wallclock_frames_needed(dt);

    // --- Production (outside long lock; symsys ticks allowed) ---------------
    std::vector<libretro_output_stream *> active;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        active.reserve(g_eng.streams.size());
        for (auto *s : g_eng.streams) {
            if (s && s->is_playing()) {
                active.push_back(s);
            }
        }
    }

    const float master_v =
        static_cast<float>(master_volume()) / 100.0f;

    // Only produce what this wall-clock interval needs — not pending+need, which
    // kept ~4500 frames (~100 ms) permanently queued and caused heavy SFX delay.
    std::size_t target_pending = need_frames;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        shed_pending_latency(need_frames);
        const std::size_t already = pending_frames();
        if (already >= need_frames) {
            target_pending = already;
        }
    }

    for (unsigned step = 0; step < kMaxPumpSteps; ++step) {
        {
            std::lock_guard<std::mutex> guard(g_eng.lock);
            if (pending_frames() >= target_pending) {
                break;
            }
        }

        active.clear();
        {
            std::lock_guard<std::mutex> guard(g_eng.lock);
            active.reserve(g_eng.streams.size());
            for (auto *s : g_eng.streams) {
                if (s && s->is_playing()) {
                    active.push_back(s);
                }
            }
        }
        if (active.empty()) {
            break;
        }

        std::size_t carry_before = 0;
        for (auto *s : active) {
            carry_before += s->carry_frames_;
        }

        for (auto *s : active) {
            s->service_pull();
        }

        {
            std::lock_guard<std::mutex> guard(g_eng.lock);
            if (pending_frames() >= target_pending) {
                break;
            }
            const std::size_t room =
                kPendingCapFrames > pending_frames()
                    ? kPendingCapFrames - pending_frames()
                    : 0;
            if (room == 0) {
                break;
            }
            const std::size_t still_need =
                target_pending > pending_frames()
                    ? target_pending - pending_frames()
                    : 0;
            const std::size_t batch_max =
                std::min({still_need, need_frames, room});
            if (batch_max == 0) {
                break;
            }
            const std::size_t produced = produce_batch(master_v, batch_max);
            trim_pending_tail();
            if (produced == 0) {
                std::size_t carry_after = 0;
                for (auto *s : active) {
                    carry_after += s->carry_frames_;
                }
                if (carry_after == carry_before) {
                    break;
                }
            }
        }
    }

    // --- Consumption: wall-clock drain (silence if production lagging) -----
    std::size_t submitted = 0;
    std::size_t pending_pre_submit = 0;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        pending_pre_submit = pending_frames();
        submitted = need_frames;
        finalize_and_submit(need_frames);
        g_eng.last_submit = now;
    }

    if ((++g_pump_serial % kAudioDiagInterval) == 0) {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        std::size_t playing = 0;
        std::string stream_info;
        for (auto *s : g_eng.streams) {
            if (!s) {
                continue;
            }
            const bool on = s->is_playing();
            if (on) {
                ++playing;
            }
            stream_info += fmt::format(
                " [{}Hz {}ch ptr={} src={} carry={} peak={} play={}]",
                s->get_sample_rate(), static_cast<unsigned>(s->get_channels()),
                static_cast<const void *>(s), s->source_tag(),
                s->carry_frames_, s->carry_peak_abs(), on ? 1 : 0);
        }
        LOG_WARN(DRIVER_AUD,
            "[eka2l1-lr-audio] submit={} need={} pre_submit={} active={} "
            "total_streams={}{}",
            submitted, need_frames, pending_pre_submit, playing,
            g_eng.streams.size(), stream_info);
    }
}

} // namespace eka2l1::libretro
