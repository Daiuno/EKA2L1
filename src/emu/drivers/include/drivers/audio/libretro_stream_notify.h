/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Legacy libretro MMF hooks — no longer used (audio thread pulls like Cubeb).
 */
#pragma once

namespace eka2l1::drivers {
struct audio_output_stream;
}

namespace eka2l1::libretro {
inline void mark_output_stream_pcm_pending(eka2l1::drivers::audio_output_stream *) {}
inline void drain_output_stream_pcm(eka2l1::drivers::audio_output_stream *) {}
inline void flush_deferred_dsp_more_buffers() {}
inline bool any_deferred_dsp_more_buffers() { return false; }
} // namespace eka2l1::libretro
