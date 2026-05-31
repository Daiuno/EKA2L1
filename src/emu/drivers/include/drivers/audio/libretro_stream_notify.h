/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Libretro-only hooks for MMF PCM push feeding (decouples SFX production from
 * audio-thread pull timing). Only 16–22 kHz PCM16 MMF streams use push-feed
 * (e.g. POP HD); standard 8 kHz MMF stays pull-driven on the audio thread.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace eka2l1::drivers {
struct audio_output_stream;
}

namespace eka2l1::libretro {
#if defined(EKA2L1_LIBRETRO)
void enable_push_feed(eka2l1::drivers::audio_output_stream *stream);
void push_output_stream_pcm(eka2l1::drivers::audio_output_stream *stream,
                            const std::int16_t *samples, std::size_t frame_count);
// OS-thread hook: request MMF more_buffer when push-feed carry runs low.
void set_push_feed_more_buffer_hook(eka2l1::drivers::audio_output_stream *stream,
                                    std::function<void()> hook);
// Service push-feed / JIT MMF on the Symbian OS thread (never audio thread).
void service_push_feed_drains();
#else
inline void enable_push_feed(eka2l1::drivers::audio_output_stream *) {}
inline void push_output_stream_pcm(eka2l1::drivers::audio_output_stream *,
                                   const std::int16_t *, std::size_t) {}
inline void set_push_feed_more_buffer_hook(eka2l1::drivers::audio_output_stream *,
                                           std::function<void()>) {}
inline void service_push_feed_drains() {}
#endif
} // namespace eka2l1::libretro
