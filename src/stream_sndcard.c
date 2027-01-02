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
/* What every system shares: when it takes over, what it publishes, and the */
/* rules of its threads. The audio is moved by the backend file of the */
/* build; see HAMLIB_STREAMING_SNDCARD.md. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "stream_sndcard.h"

#ifdef HAVE_STREAM_SNDCARD

#include "stream.h"
#include "stream_time.h"
#include "hamlib/rig_state.h"
#include "misc.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


static int driver_has_streams(const struct rig_caps *caps,
                              const struct rig_stream_state *state)
{
    return caps->stream_open || caps->stream_close || caps->stream_read
           || caps->stream_write || caps->stream_drain || caps->stream_pause
           || caps->stream_resume || caps->stream_apply_metadata
           || caps->stream_hardware_time
           || (caps->stream_caps && caps->stream_caps[0].formats != 0)
           || state->session_caps;
}


/* The value of a hexadecimal digit, or -1 */
static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }

    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }

    return -1;
}


void stream_sndcard_decode_name(const char *in, char *out, size_t out_size)
{
    size_t n = 0;

    if (out_size == 0)
    {
        return;
    }

    while (*in && n + 1 < out_size)
    {
        /* The second digit is read only when the first is one, so never
         * behind the end of in. */
        int high = *in == '%' ? hex_value(in[1]) : -1;
        int low = high >= 0 ? hex_value(in[2]) : -1;

        if (low >= 0 && (high || low))
        {
            out[n++] = (char)(high * 16 + low);
            in += 3;
        }
        else
        {
            out[n++] = *in++;
        }
    }

    out[n] = '\0';
}


int stream_sndcard_install(RIG *rig)
{
    if (!rig || !rig->caps)
    {
        return -RIG_EINVAL;
    }

    const struct rig_state *rs = STATE(rig);
    struct rig_stream_state *state = rs->stream_state;

    if ((!rs->stream_sndcard_capture[0] && !rs->stream_sndcard_playback[0])
            || !state || state->fallback_ops
            || driver_has_streams(rig->caps, state))
    {
        return RIG_OK;
    }

    struct sndcard_names *names = calloc(1, sizeof(*names));

    if (!names)
    {
        return -RIG_ENOMEM;
    }

    stream_sndcard_decode_name(rs->stream_sndcard_capture, names->capture,
                               sizeof(names->capture));
    stream_sndcard_decode_name(rs->stream_sndcard_playback, names->playback,
                               sizeof(names->playback));

    struct rig_stream_caps list[2];
    int count = 0;

    memset(list, 0, sizeof(list));

    if (names->capture[0])
    {
        list[count++].type = RIG_STREAM_TYPE_AUDIO_RX;
    }

    if (names->playback[0])
    {
        list[count++].type = RIG_STREAM_TYPE_AUDIO_TX;
    }

    for (int i = 0; i < count; i++)
    {
        list[i].formats = RIG_STREAM_FORMAT_PCM_S16;
        list[i].sample_rates[0] = SNDCARD_RATE;
        list[i].channels[0] = SNDCARD_CHANNELS;
        list[i].max_streams = 1;
    }

    int ret = stream_set_session_caps(rig, list, count);

    if (ret != RIG_OK)
    {
        free(names);
        return ret;
    }

    state->fallback_priv = names;
    state->fallback_ops = &stream_sndcard_backend_ops;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: capture \"%s\", playback \"%s\"\n",
              __func__, names->capture, names->playback);
    return RIG_OK;
}


/* ------------------------------------------------------------------ */
/* Receive                                                             */
/* ------------------------------------------------------------------ */

void stream_sndcard_rx_anchor(struct rig_stream *stream, uint64_t sample_index,
                              int64_t ns, uint32_t flags)
{
    struct rig_stream_time_anchor anchor;

    memset(&anchor, 0, sizeof(anchor));
    anchor.sample_index = sample_index;
    stream_time_from_ns(ns, &anchor.seconds, &anchor.picoseconds);
    anchor.source = RIG_STREAM_TIME_SRC_HOST;
    anchor.accuracy = RIG_STREAM_TIME_ACC_MS;
    anchor.flags = flags;
    rig_stream_push_time_anchor(stream, &anchor);
}


/* ------------------------------------------------------------------ */
/* Transmit                                                            */
/* ------------------------------------------------------------------ */

/* stream_tx_wait_locked() with a timeout counts an underrun for each one that
 * expires; here an underrun is the device running dry, counted once. */
enum stream_tx_wait_result stream_sndcard_tx_wait_locked(
    struct rig_stream *stream, size_t frame_bytes, int timeout_ms)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    enum stream_tx_wait_result result =
        stream_tx_wait_locked(stream, frame_bytes, 0, 0);

    if (result != STREAM_TX_TIMEOUT)
    {
        return result;
    }

    struct timespec ts;
    clock_gettime(rb->use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
    ts.tv_nsec += timeout_ms * NS_PER_MS;

    if (ts.tv_nsec >= NS_PER_SEC)
    {
        ts.tv_sec++;
        ts.tv_nsec -= NS_PER_SEC;
    }

    pthread_cond_timedwait(&rb->data_available, &rb->lock, &ts);
    return stream_tx_wait_locked(stream, frame_bytes, 0, 0);
}


/* The application keys the radio itself; here a mark only tells that silence
 * is meant. */
uint64_t stream_sndcard_tx_marks(struct rig_stream *stream, int *in_audio)
{
    struct rig_stream_tx_target mark;
    uint64_t next_index = stream_first_readable_index(stream);

    while (rig_stream_pop_tx_target(stream, next_index, &mark))
    {
        if (mark.flags & RIG_STREAM_TIME_FLAG_EOB)
        {
            *in_audio = mark.sample_index < next_index;
        }
    }

    return next_index;
}


/* Audio is not due at the end of a marked burst, in a pause or a mute, nor at
 * the end of what a drain waits for. next_index is the first sample not
 * played. */
int stream_sndcard_tx_ran_dry(struct rig_stream *stream,
                              const struct sndcard_tx *tx, int in_audio,
                              int in_hand, uint64_t next_index)
{
    pthread_mutex_lock(&stream->ringbuf.lock);
    int waiting = in_hand || stream->ringbuf.count > 0;
    int due = in_audio && (waiting || !tx->drainers) && !stream->paused
              && !stream->muted;

    if (due)
    {
        stream->ringbuf.underrun_count++;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);

    if (due)
    {
        struct rig_stream_write_status ev;

        memset(&ev, 0, sizeof(ev));
        ev.event = RIG_STREAM_WRITE_EVENT_UNDERRUN;
        ev.sample_index = next_index;
        rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: underrun at sample %llu\n",
                  __func__, stream->id, (unsigned long long)next_index);
        stream_record_write_status(stream, &ev, 0);
    }

    return due;
}


/* Wait until the ring and the device have played everything. */
int stream_sndcard_tx_drain(struct rig_stream *stream, struct sndcard_tx *tx,
                            int timeout_ms)
{
    if (!tx)
    {
        return stream_drain_ring(stream, timeout_ms, NULL);
    }

    pthread_mutex_lock(&stream->ringbuf.lock);
    tx->drainers++;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    int ret = stream_drain_ring(stream, timeout_ms, &tx->status);

    pthread_mutex_lock(&stream->ringbuf.lock);
    tx->drainers--;
    pthread_mutex_unlock(&stream->ringbuf.lock);
    return ret;
}

#endif /* HAVE_STREAM_SNDCARD */
