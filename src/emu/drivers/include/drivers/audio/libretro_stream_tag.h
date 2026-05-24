/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Optional source tag for the next libretro audio output stream. Drivers call
 * this immediately before audio_driver::new_output_stream(); libretro_audio.cpp
 * consumes the tag when the stream is actually created.
 */
#pragma once

namespace eka2l1::drivers::detail {
#if defined(EKA2L1_LIBRETRO)
void tag_next_output_stream(const char *source);
#else
inline void tag_next_output_stream(const char *) {}
#endif
} // namespace eka2l1::drivers::detail
