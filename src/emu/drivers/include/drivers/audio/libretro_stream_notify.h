/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Libretro-only hooks for MMF PCM push feeding (decouples SFX production from
 * audio-thread pull timing). Non-libretro builds compile these to no-ops.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace eka2l1::drivers {
struct audio_output_stream;
}

namespace eka2l1::libretro {
#if defined(EKA2L1_LIBRETRO)
void enable_push_feed(eka2l1::drivers::audio_output_stream *stream);
void push_output_stream_pcm(eka2l1::drivers::audio_output_stream *stream,
                            const std::int16_t *samples, std::size_t frame_count);
// Drain MMF DSP ring buffers on the Symbian OS thread (never from audio thread).
void service_push_feed_drains();
#else
inline void enable_push_feed(eka2l1::drivers::audio_output_stream *) {}
inline void push_output_stream_pcm(eka2l1::drivers::audio_output_stream *,
                                   const std::int16_t *, std::size_t) {}
inline void service_push_feed_drains() {}
#endif
} // namespace eka2l1::libretro
