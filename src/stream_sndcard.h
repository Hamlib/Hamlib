/*
 *  Hamlib streaming subsystem
 *  Copyright (c) 2026 by Sardar Azari AC8L
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* Sound card audio source for rigs whose driver has no streams. */

#ifndef HAMLIB_STREAM_SNDCARD_H
#define HAMLIB_STREAM_SNDCARD_H

#include <hamlib/rig.h>

#ifdef HAVE_STREAM_SNDCARD

#include "hamlib/rig_state.h"
#include "stream.h"

#include <stddef.h>
#include <stdint.h>

#define SNDCARD_RATE              48000
#define SNDCARD_CHANNELS          1
#define SNDCARD_PERIOD_FRAMES     480   /* 10 ms */
#define SNDCARD_PLAYBACK_PERIODS  8     /* At most 80 ms in flight */

/* Longest wait for the device or the ring, which bounds a close */
#define SNDCARD_WAIT_MS           100
/* Ring wait while the device still holds audio: its end is polled for */
#define SNDCARD_BUSY_WAIT_MS      10
/* Audio too short to start the device by itself is played after this long
 * without more */
#define SNDCARD_START_IDLE_MS     50
#define SNDCARD_IDLE_MS           10

#define NS_PER_MS                 1000000LL
#define NS_PER_SEC                1000000000LL

/* The device names as they were at rig_open() */
struct sndcard_names
{
    char capture[sizeof(((struct rig_state *)0)->stream_sndcard_capture)];
    char playback[sizeof(((struct rig_state *)0)->stream_sndcard_playback)];
};

/* What the drain and the transmit thread share. Protected by
 * stream->ringbuf.lock */
struct sndcard_tx
{
    int drainers;       /* Callers inside the drain */
    int status;         /* -RIG_ETIMEOUT while audio taken from the ring is
                         * not played yet, else RIG_OK */
};

/* The stream callbacks of the backend; a build has one backend file */
extern const struct rig_stream_ops stream_sndcard_backend_ops;

/* Serve the rig's audio streams from the sound card named by the
 * stream_sndcard_capture and stream_sndcard_playback conf tokens. rig_open()
 * calls this once the stream state exists. Does nothing and returns RIG_OK
 * when the driver has streams of its own or when neither name is set. The
 * names are copied: a later rig_set_conf() has no effect until the next
 * rig_open(). Opens no device. */
int stream_sndcard_install(RIG *rig);

/* Writes the decoded device name to out, NUL-terminated and cut to out_size
 * bytes. %XX stands for the character with that hexadecimal value; %00 and a
 * % without two hexadecimal digits stay as written. */
void stream_sndcard_decode_name(const char *in, char *out, size_t out_size);

/* The rules of the transmit and receive threads that every backend follows */

/* Wait up to timeout_ms for a frame to play. Caller holds ringbuf.lock. */
enum stream_tx_wait_result stream_sndcard_tx_wait_locked(
    struct rig_stream *stream, size_t frame_bytes, int timeout_ms);

/* Take the burst marks that playing has reached; clears *in_audio at the end
 * of a marked burst. Returns the index of the first sample not yet taken. */
uint64_t stream_sndcard_tx_marks(struct rig_stream *stream, int *in_audio);

/* The device ran dry before next_index. Counts and reports one underrun when
 * audio was still due: in_audio set, not paused, not muted. In a drain that is
 * so only if audio is waiting, in the ring or already taken (in_hand);
 * otherwise it is the end. Returns 1 when it was reported. */
int stream_sndcard_tx_ran_dry(struct rig_stream *stream,
                              const struct sndcard_tx *tx, int in_audio,
                              int in_hand, uint64_t next_index);

/* The stream's drain. tx is NULL for a receive stream. */
int stream_sndcard_tx_drain(struct rig_stream *stream, struct sndcard_tx *tx,
                            int timeout_ms);

/* Push a host-clock anchor: the sample at sample_index was taken at ns
 * (as stream_time_to_ns() counts). */
void stream_sndcard_rx_anchor(struct rig_stream *stream, uint64_t sample_index,
                              int64_t ns, uint32_t flags);

#else

static inline int stream_sndcard_install(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

#endif /* HAVE_STREAM_SNDCARD */

#endif /* HAMLIB_STREAM_SNDCARD_H */
