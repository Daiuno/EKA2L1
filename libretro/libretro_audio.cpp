// SPDX-License-Identifier: GPL-3.0-or-later
//
// EKA2L1 libretro audio — Cubeb-style dedicated audio thread.
//
// Android pulls PCM on an independent device/audio thread while Symbian runs
// on a dedicated OS thread. libretro mirrors that: OS thread runs symsys->loop(),
// audio thread pulls/mixes, main thread drains GL.
// retro_run only presents video; it does not run Symbian.

#include "libretro_audio.h"
#include "libretro_host.h"
#include "libretro_throttle.h"
#include "libretro_internal.h"

#include <drivers/audio/backend/baeplat_impl.h>
#include <drivers/audio/libretro_stream_tag.h>
#include <drivers/audio/libretro_stream_notify.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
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

constexpr std::uint32_t kOutRate          = 44100;
constexpr std::size_t   kChannels         = 2;
constexpr std::size_t   kAudioChunkFrames = 512U; // ~11.6 ms @ 44.1 kHz (Android-like)

constexpr unsigned kMaxPullRounds       = 8;
constexpr unsigned kDeferredPullPasses  = 8;
constexpr std::size_t kMaxCarryFrames   = 24000;
constexpr unsigned kAudioDiagInterval   = 120; // ~1.4 s at audio-thread rate

// Mix quieter than this is treated as digital silence (reduces idle hiss).
constexpr float kNoiseGateLinear = 1.0f / 1024.0f;

static std::atomic<std::uint64_t> g_pump_serial{0};

// Max queued PCM per chunk (should not accumulate across chunks).
constexpr std::size_t kPendingCapFrames = kAudioChunkFrames * 2U;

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
            ((sample_rate ? sample_rate : 8000U) * kAudioChunkFrames / kOutRate + 8U) * ch);
    }

    ~libretro_output_stream() override;

    void prepare_release() {
        alive_.store(false, std::memory_order_release);
        playing_.store(false, std::memory_order_release);
        pausing_.store(false, std::memory_order_release);
        cb_ = nullptr;
        os_more_buffer_hook_ = nullptr;

        int spins = 0;
        while (in_pull_.load(std::memory_order_acquire) > 0 && ++spins < 10000) {
            std::this_thread::yield();
        }
    }

    bool is_alive() const {
        return alive_.load(std::memory_order_acquire);
    }

    void set_push_feed(const bool on) {
        push_feed_.store(on, std::memory_order_release);
    }

    bool push_feed_enabled() const {
        return push_feed_.load(std::memory_order_acquire);
    }

    std::size_t carry_frame_count() const {
        const std::lock_guard<std::mutex> guard(carry_mutex_);
        return carry_frames_;
    }

    // Called from Symbian OS thread when MMF WriteL delivers PCM.
    void append_push_pcm(const std::int16_t *samples, const std::size_t frames) {
        if (!samples || frames == 0 ||
            !alive_.load(std::memory_order_acquire)) {
            return;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return;
        }

        const std::lock_guard<std::mutex> guard(carry_mutex_);
        if (carry_frames_ + frames > kMaxCarryFrames) {
            const std::size_t excess =
                (carry_frames_ + frames) - kMaxCarryFrames;
            const std::size_t drop_amt = std::min(excess, carry_frames_);
            if (drop_amt > 0) {
                drop_unlocked(drop_amt);
            }
        }
        const std::size_t old = carry_.size();
        carry_.resize(old + frames * ch);
        std::memcpy(carry_.data() + old, samples, frames * ch * sizeof(std::int16_t));
        carry_frames_ += frames;
    }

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

    std::uint64_t push_shed_frames_total() const {
        return diag_push_shed_frames_;
    }

    bool mmf_needs_jit_os_pull() const {
        if (push_feed_.load(std::memory_order_acquire)) {
            return false;
        }
        const char *t = source_tag_;
        return t && (std::strcmp(t, "dsp.set_properties") == 0 ||
                     std::strcmp(t, "dsp.start_default") == 0);
    }

    // JIT/r12l1: MMF data_callback must run on the Symbian OS thread (see
    // libretro_host.cpp). Rate-limited pull into carry — no write() push.
    void jit_os_pull_assist() {
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire) || !cb_ ||
            !mmf_needs_jit_os_pull()) {
            return;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return;
        }
        const eka2l1::drivers::data_callback live_cb = cb_;
        if (!live_cb) {
            return;
        }

        const std::size_t target = target_carry_frames();
        std::size_t deficit = 0;
        {
            const std::lock_guard<std::mutex> guard(carry_mutex_);
            if (carry_frames_ >= target) {
                return;
            }
            deficit = target - carry_frames_;
        }

        const std::size_t chunk = std::min(pull_chunk(), deficit);
        if (chunk == 0) {
            return;
        }

        thread_local std::vector<std::int16_t> scratch;
        scratch.resize(chunk * ch);
        const std::size_t got = live_cb(scratch.data(), chunk);
        if (got == 0) {
            return;
        }
        append_push_pcm(scratch.data(), got);
    }

    std::vector<std::int16_t> carry_;
    std::size_t               carry_frames_ = 0;
    double                    frac_pos_     = 0.0;

    std::size_t pull_chunk() const {
        if (sample_rate == 0) {
            return 1;
        }
        return std::max<std::size_t>(
            1U, static_cast<std::size_t>(
                (static_cast<std::uint64_t>(sample_rate) * kAudioChunkFrames) /
                static_cast<std::uint64_t>(kOutRate)));
    }

    // ~100 ms for 44.1 kHz BGM; ~150 ms for 16–22 kHz MMF SFX (jitter buffer).
    std::size_t target_carry_frames() const {
        const std::size_t chunk = pull_chunk();
        if (sample_rate == 0) {
            return chunk * 6U;
        }
        const std::uint32_t cap_ms =
            (sample_rate <= 22050U) ? 200U : 100U;
        return std::max(chunk * 6U,
            static_cast<std::size_t>(sample_rate) * cap_ms / 1000U);
    }

    void shed_carry_latency() {
        const std::lock_guard<std::mutex> guard(carry_mutex_);
        shed_carry_latency_unlocked();
    }

    void shed_carry_latency_unlocked() {
        const std::size_t target = target_carry_frames();
        if (carry_frames_ > target) {
            const std::size_t drop = carry_frames_ - target;
            if (push_feed_.load(std::memory_order_acquire) && drop > 0) {
                ++diag_push_shed_calls_;
                diag_push_shed_frames_ += drop;
                if ((diag_push_shed_calls_ <= 5U) ||
                    (diag_push_shed_calls_ % 50U) == 0U) {
                    EKA2L1_LR_LOG_FMT(RETRO_LOG_INFO,
                        "[eka2l1-lr-audio] push-feed shed src={} {}Hz drop={} carry={} target={} "
                        "total_shed_frames={}",
                        source_tag_, sample_rate, drop, carry_frames_, target,
                        diag_push_shed_frames_);
                }
            }
            drop_unlocked(drop);
        }
    }

    std::int16_t carry_peak_abs() const {
        const std::lock_guard<std::mutex> guard(carry_mutex_);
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

    // MMF ring-buffer drain + more_buffer — OS thread only (see service_push_feed_on_os_thread).
    void service_push_feed_on_os_thread() {
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire) ||
            !push_feed_.load(std::memory_order_acquire)) {
            return;
        }

        const std::size_t target = target_carry_frames();
        std::size_t       carry  = 0;
        {
            const std::lock_guard<std::mutex> guard(carry_mutex_);
            carry = carry_frames_;
        }

        if (carry >= target / 2U) {
            return;
        }

        if (os_more_buffer_hook_) {
            os_more_buffer_hook_();
            ++diag_push_more_buffer_calls_;
            if ((diag_push_more_buffer_calls_ <= 5U) ||
                (diag_push_more_buffer_calls_ % 200U) == 0U) {
                EKA2L1_LR_LOG_FMT(RETRO_LOG_INFO,
                    "[eka2l1-lr-audio] push-feed more_buffer src={} {}Hz carry={} target={} calls={}",
                    source_tag_, sample_rate, carry, target,
                    diag_push_more_buffer_calls_);
            }
        }
    }

    void set_os_more_buffer_hook(std::function<void()> hook) {
        os_more_buffer_hook_ = std::move(hook);
    }

    // Legacy: blind data_callback drain — do not use for push-feed (see service_push_feed_on_os_thread).
    void drain_mmf_on_os_thread() {
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire) ||
            !push_feed_.load(std::memory_order_acquire) || !cb_) {
            return;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return;
        }
        const eka2l1::drivers::data_callback live_cb = cb_;
        if (!live_cb) {
            return;
        }
        const std::size_t chunk = pull_chunk();
        thread_local std::vector<std::int16_t> scratch;
        for (unsigned p = 0; p < kDeferredPullPasses; ++p) {
            scratch.resize(chunk * ch);
            (void)live_cb(scratch.data(), chunk);
        }
    }

    void service_pull() {
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire) || !cb_) {
            return;
        }
        if (push_feed_.load(std::memory_order_acquire) ||
            (state().jit_cpu_backend && mmf_needs_jit_os_pull())) {
            shed_carry_latency();
            return;
        }
        shed_carry_latency();
        const std::size_t target = target_carry_frames();
        {
            const std::lock_guard<std::mutex> guard(carry_mutex_);
            if (carry_frames_ >= target) {
                return;
            }
        }
        const unsigned passes = kDeferredPullPasses;
        for (unsigned p = 0; p < passes; ++p) {
            {
                const std::lock_guard<std::mutex> guard(carry_mutex_);
                if (carry_frames_ >= target) {
                    break;
                }
            }
            const std::size_t before = carry_frames_;
            pull(std::min(pull_chunk(), target - before));
            {
                const std::lock_guard<std::mutex> guard(carry_mutex_);
                if (carry_frames_ >= target || carry_frames_ <= before) {
                    break;
                }
            }
        }
    }

    std::size_t pull(const std::size_t n_frames_in) {
        if (!alive_.load(std::memory_order_acquire) ||
            n_frames_in == 0 || !cb_) {
            return 0;
        }
        const std::uint8_t ch = get_channels();
        if (ch == 0) {
            return 0;
        }

        const eka2l1::drivers::data_callback cb = cb_;
        if (!cb) {
            return 0;
        }

        struct pull_guard {
            std::atomic<int> &counter;
            explicit pull_guard(std::atomic<int> &c)
                : counter(c) {
                counter.fetch_add(1, std::memory_order_acq_rel);
            }
            ~pull_guard() {
                counter.fetch_sub(1, std::memory_order_acq_rel);
            }
        } guard(in_pull_);

        if (!alive_.load(std::memory_order_acquire)) {
            return 0;
        }

        const eka2l1::drivers::data_callback live_cb = cb_;
        if (!live_cb) {
            return 0;
        }

        // Push-feed / JIT MMF: carry filled on OS thread; never pull here.
        if (push_feed_.load(std::memory_order_acquire) ||
            (state().jit_cpu_backend && mmf_needs_jit_os_pull())) {
            return 0;
        }

        std::size_t n_frames = n_frames_in;
        std::lock_guard<std::mutex> carry_guard(carry_mutex_);

        if (carry_frames_ + n_frames > kMaxCarryFrames) {
            const std::size_t excess =
                (carry_frames_ + n_frames) - kMaxCarryFrames;
            const std::size_t drop_amt = std::min(excess, carry_frames_);
            if (drop_amt > 0) {
                drop_unlocked(drop_amt);
            }
        }

        shed_carry_latency_unlocked();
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
        const std::size_t got = live_cb(carry_.data() + old, n_frames);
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
        const std::lock_guard<std::mutex> guard(carry_mutex_);
        drop_unlocked(n);
    }

    void drop_unlocked(const std::size_t n) {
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
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire)) {
            return 0;
        }
        const std::lock_guard<std::mutex> guard(carry_mutex_);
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

    void ensure_source(eka2l1::system * /*symsys*/, int & /*os_ticks*/,
                       const std::size_t min_src_frames) {
        if (!playing_.load(std::memory_order_acquire) || !cb_) {
            return;
        }
        if (carry_frames_ >= min_src_frames) {
            return;
        }
        const std::size_t chunk = pull_chunk();
        for (unsigned p = 0;
             p < kMaxPullRounds && carry_frames_ < min_src_frames; ++p) {
            const std::size_t before = carry_frames_;
            pull(std::min(min_src_frames - carry_frames_, chunk));
            if (carry_frames_ >= min_src_frames || carry_frames_ <= before) {
                break;
            }
        }
    }

    // Resample up to `max_out` stereo frames into `acc` (+=, interleaved float).
    std::size_t produce_into(std::vector<float> &acc, const std::size_t max_out,
                             const float gain) {
        if (!alive_.load(std::memory_order_acquire) ||
            !playing_.load(std::memory_order_acquire)) {
            return 0;
        }

        const std::lock_guard<std::mutex> guard(carry_mutex_);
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
            drop_unlocked(consumed);
        }
        return out;
    }

private:
    eka2l1::drivers::data_callback cb_;
    const char                     *source_tag_;
    mutable std::mutex              carry_mutex_;
    std::atomic_bool                push_feed_{false};
    std::atomic_bool                alive_{true};
    std::atomic_bool                playing_{false};
    std::atomic_bool                pausing_{false};
    std::atomic<int>                in_pull_{0};
    std::atomic<std::uint64_t>      frames_consumed_{0};
    std::atomic<float>              volume_{1.0f};
    std::function<void()>           os_more_buffer_hook_;
    std::uint64_t                   diag_push_more_buffer_calls_ = 0;
    std::uint64_t                   diag_push_shed_calls_        = 0;
    std::uint64_t                   diag_push_shed_frames_       = 0;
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
    std::vector<float>                    pending;
    std::vector<float>                    batch;
    std::vector<std::int16_t>             out_pcm;
    dc_blocker                            dc_l;
    dc_blocker                            dc_r;
};

static audio_engine g_eng;

std::size_t pending_frames() {
    return g_eng.pending.size() / kChannels;
}

// Mix up to max_out frames per stream independently (BAE-style), then sum.
// Starved streams (peek == 0) are skipped so one dry SFX path cannot mute BGM.
std::size_t produce_batch(const float master_v, const std::size_t max_out) {
    std::size_t n_contrib = 0;

    for (auto *s : g_eng.streams) {
        if (!s || !s->is_alive() || !s->is_playing()) {
            continue;
        }
        if (s->peek_out_frames(max_out) == 0) {
            continue;
        }
        ++n_contrib;
    }
    if (n_contrib == 0) {
        return 0;
    }

    const float mix_gain =
        n_contrib > 1U
            ? 1.0f / std::sqrt(static_cast<float>(n_contrib))
            : 1.0f;

    g_eng.batch.assign(max_out * kChannels, 0.0f);
    std::size_t max_produced = 0;
    for (auto *s : g_eng.streams) {
        if (!s || !s->is_alive() || !s->is_playing()) {
            continue;
        }
        if (s->peek_out_frames(max_out) == 0) {
            continue;
        }
        const std::size_t got =
            s->produce_into(g_eng.batch, max_out, master_v * mix_gain);
        max_produced = std::max(max_produced, got);
    }
    if (max_produced == 0) {
        return 0;
    }

    const std::size_t old = g_eng.pending.size();
    g_eng.pending.resize(old + max_out * kChannels);
    for (std::size_t i = 0; i < max_out * kChannels; ++i) {
        g_eng.pending[old + i] = g_eng.batch[i];
    }
    return max_produced;
}

void finalize_and_submit(const std::size_t frames, const bool force_silent) {
    if (frames == 0 || !audio_batch_cb) {
        return;
    }

    g_eng.out_pcm.resize(frames * kChannels);

    if (force_silent) {
        std::memset(g_eng.out_pcm.data(), 0,
                    frames * kChannels * sizeof(std::int16_t));
        g_eng.dc_l.reset();
        g_eng.dc_r.reset();
        audio_batch_cb(g_eng.out_pcm.data(), frames);
        g_eng.pending.clear();
        return;
    }

    float mix_peak = 0.0f;
    for (std::size_t f = 0; f < frames; ++f) {
        float l = 0.0f;
        float r = 0.0f;
        if (f * kChannels + 1 < g_eng.pending.size()) {
            l = g_eng.pending[f * kChannels + 0];
            r = g_eng.pending[f * kChannels + 1];
        }
        mix_peak = std::max(mix_peak, std::abs(l));
        mix_peak = std::max(mix_peak, std::abs(r));
    }

    if (mix_peak < kNoiseGateLinear) {
        std::memset(g_eng.out_pcm.data(), 0,
                    frames * kChannels * sizeof(std::int16_t));
        g_eng.dc_l.reset();
        g_eng.dc_r.reset();
        audio_batch_cb(g_eng.out_pcm.data(), frames);
        g_eng.pending.clear();
        return;
    }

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

void enable_push_feed(eka2l1::drivers::audio_output_stream *stream) {
    if (!stream) {
        return;
    }
    static_cast<libretro_output_stream *>(stream)->set_push_feed(true);
}

void push_output_stream_pcm(eka2l1::drivers::audio_output_stream *stream,
                            const std::int16_t *samples,
                            const std::size_t frame_count) {
    if (!stream || !samples || frame_count == 0) {
        return;
    }
    static_cast<libretro_output_stream *>(stream)->append_push_pcm(samples,
        frame_count);
}

void set_push_feed_more_buffer_hook(eka2l1::drivers::audio_output_stream *stream,
                                    std::function<void()> hook) {
    if (!stream) {
        return;
    }
    static_cast<libretro_output_stream *>(stream)->set_os_more_buffer_hook(
        std::move(hook));
}

void service_push_feed_drains() {
    if (os_shutdown_requested()) {
        return;
    }

    const bool jit = state().jit_cpu_backend;
    std::vector<libretro_output_stream *> snapshot;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        snapshot = g_eng.streams;
    }
    for (auto *s : snapshot) {
        if (!s || !s->is_alive() || !s->is_playing()) {
            continue;
        }
        if (s->push_feed_enabled()) {
            s->service_push_feed_on_os_thread();
        } else if (jit) {
            s->jit_os_pull_assist();
        }
    }
}

libretro_output_stream::~libretro_output_stream() {
    prepare_release();
    std::lock_guard<std::mutex> guard(g_eng.lock);
    auto &v = g_eng.streams;
    v.erase(std::remove(v.begin(), v.end(), this), v.end());
}

libretro_audio_driver::libretro_audio_driver(std::uint32_t initial_master_volume,
                                             eka2l1::drivers::player_type preferred_midi)
    : eka2l1::drivers::audio_driver(initial_master_volume, preferred_midi) {
    BAE_SetActiveAudioDriver(this);
    g_eng.pending.reserve(kPendingCapFrames * kChannels);
    audio_running_.store(true, std::memory_order_release);
    audio_thread_ = std::thread(&libretro_audio_driver::audio_thread_main, this);
    EKA2L1_LR_LOG(RETRO_LOG_WARN, "[eka2l1-lr-audio] dedicated audio thread started");
}

libretro_audio_driver::~libretro_audio_driver() {
    quiesce_for_shutdown();
    (void)join_audio_thread(2000);
    BAE_DriverDeactivated(this);
    std::lock_guard<std::mutex> guard(g_eng.lock);
    g_eng.streams.clear();
    g_eng.pending.clear();
}

bool libretro_audio_driver::join_audio_thread(const int timeout_ms) {
    if (!audio_thread_.joinable()
        || audio_thread_detached_.load(std::memory_order_acquire)) {
        return true;
    }

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (!audio_exited_.load(std::memory_order_acquire)
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    if (audio_exited_.load(std::memory_order_acquire)) {
        audio_thread_.join();
        return true;
    }

    audio_thread_.detach();
    audio_thread_detached_.store(true, std::memory_order_release);
    mark_engine_teardown_cooldown();
    EKA2L1_LR_LOG(RETRO_LOG_ERROR,
        "[eka2l1-lr-audio] audio thread did not exit in time — detaching as last resort");
    return false;
}

void libretro_audio_driver::force_detach_for_shutdown() {
    quiesce_for_shutdown();
    (void)join_audio_thread(500);
}

void libretro_audio_driver::quiesce_for_shutdown() {
    audio_running_.store(false, std::memory_order_release);

    std::vector<libretro_output_stream *> snapshot;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        snapshot.reserve(g_eng.streams.size());
        for (auto *s : g_eng.streams) {
            snapshot.push_back(static_cast<libretro_output_stream *>(s));
        }
    }

    for (auto *s : snapshot) {
        if (s) {
            s->prepare_release();
        }
    }
}

std::unique_ptr<eka2l1::drivers::audio_output_stream>
libretro_audio_driver::new_output_stream(std::uint32_t sample_rate,
                                         std::uint8_t channels,
                                         eka2l1::drivers::data_callback callback) {
    const char *source = g_next_output_stream_source;
    g_next_output_stream_source = "unknown";

    auto stream = std::make_unique<libretro_output_stream>(
        this, sample_rate, channels, std::move(callback), source);
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        g_eng.streams.push_back(stream.get());
        EKA2L1_LR_LOG_FMT(RETRO_LOG_INFO,
            "[eka2l1-lr-audio] new output stream {} Hz {} ch ptr={} src={} (total {})",
            sample_rate, static_cast<unsigned>(channels ? channels : 1),
            static_cast<const void *>(stream.get()), source,
            g_eng.streams.size());
    }
    return stream;
}

std::unique_ptr<eka2l1::drivers::audio_input_stream>
libretro_audio_driver::new_input_stream(std::uint32_t sample_rate,
                                        std::uint8_t channels,
                                        eka2l1::drivers::data_callback /*cb*/) {
    return std::make_unique<null_input_stream>(this, sample_rate, channels);
}

void libretro_audio_driver::service_carry() {}

void libretro_audio_driver::service_pending_pcm() {}

bool libretro_audio_driver::sfx_needs_symbian_tick() const {
    return false;
}

unsigned libretro_audio_driver::service_interval_hint() {
    return 6U;
}

void libretro_audio_driver::pump() {
    // Playback is driven by audio_thread_main().
}

void libretro_audio_driver::run_audio_chunk(const std::size_t frames) {
    if (frames == 0 || !audio_batch_cb) {
        return;
    }

    std::vector<libretro_output_stream *> snapshot;
    {
        std::lock_guard<std::mutex> guard(g_eng.lock);
        snapshot = g_eng.streams;
    }

    for (unsigned round = 0; round < kMaxPullRounds; ++round) {
        std::size_t carry_before = 0;
        for (auto *s : snapshot) {
            if (s && s->is_alive()) {
                carry_before += s->carry_frame_count();
            }
        }
        for (auto *s : snapshot) {
            if (s && s->is_alive() && s->is_playing()) {
                s->service_pull();
            }
        }
        std::size_t carry_after = 0;
        for (auto *s : snapshot) {
            if (s && s->is_alive()) {
                carry_after += s->carry_frame_count();
            }
        }
        if (carry_after == carry_before) {
            break;
        }
    }

    const float master_v =
        static_cast<float>(master_volume()) / 100.0f;

    std::lock_guard<std::mutex> guard(g_eng.lock);
    g_eng.pending.clear();
    const std::size_t produced = produce_batch(master_v, frames);
    finalize_and_submit(frames, produced == 0);

    if ((++g_pump_serial % kAudioDiagInterval) == 0) {
        std::size_t playing = 0;
        std::string stream_info;
        for (auto *s : g_eng.streams) {
            if (!s || !s->is_alive()) {
                continue;
            }
            const bool on = s->is_playing();
            if (on) {
                ++playing;
            }
            stream_info += fmt::format(
                " [{}Hz {}ch ptr={} src={} carry={} peak={} play={} push={} shed={}]",
                s->get_sample_rate(), static_cast<unsigned>(s->get_channels()),
                static_cast<const void *>(s), s->source_tag(),
                s->carry_frame_count(), s->carry_peak_abs(), on ? 1 : 0,
                s->push_feed_enabled() ? 1 : 0,
                s->push_feed_enabled() ? s->push_shed_frames_total() : 0U);
        }
        EKA2L1_LR_LOG_FMT(RETRO_LOG_INFO,
            "[eka2l1-lr-audio] chunk={} active={} total_streams={}{}",
            frames, playing, g_eng.streams.size(), stream_info);
    }
}

void libretro_audio_driver::audio_thread_main() {
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::microseconds(
        static_cast<long long>(kAudioChunkFrames) * 1000000LL /
        static_cast<long long>(kOutRate));

    auto next_wake = clock::now();

    while (audio_running_.load(std::memory_order_acquire)) {
        if (emulation_is_paused()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            next_wake = clock::now();
            continue;
        }

        if (audio_batch_cb) {
            run_audio_chunk(kAudioChunkFrames);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            next_wake = clock::now();
            continue;
        }

        next_wake += period;
        std::this_thread::sleep_until(next_wake);
    }

    audio_exited_.store(true, std::memory_order_release);
}

void shutdown_libretro_audio_globals() {
    std::lock_guard<std::mutex> guard(g_eng.lock);
    g_eng.streams.clear();
    g_eng.pending.clear();
    g_eng.batch.clear();
    g_eng.out_pcm.clear();
    g_eng.dc_l.reset();
    g_eng.dc_r.reset();
}

void flush_libretro_audio_buffers() {
    std::lock_guard<std::mutex> guard(g_eng.lock);
    for (auto *s : g_eng.streams) {
        if (!s || !s->is_alive()) {
            continue;
        }
        const std::size_t n = s->carry_frame_count();
        if (n > 0) {
            s->drop(n);
        }
    }
    g_eng.pending.clear();
    g_eng.batch.clear();
    g_eng.out_pcm.clear();
    g_eng.dc_l.reset();
    g_eng.dc_r.reset();
}

void quiesce_libretro_audio_for_shutdown() {
    auto &st = state();
    if (!st.audio_driver) {
        return;
    }

    auto *drv = static_cast<libretro_audio_driver *>(st.audio_driver.get());
    drv->quiesce_for_shutdown();
    flush_libretro_audio_buffers();
}

void force_detach_libretro_audio_thread() {
    auto &st = state();
    if (!st.audio_driver) {
        return;
    }

    auto *drv = static_cast<libretro_audio_driver *>(st.audio_driver.get());
    drv->force_detach_for_shutdown();
    flush_libretro_audio_buffers();
}

} // namespace eka2l1::libretro
