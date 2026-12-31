/*
 *  Hamlib streaming subsystem
 *  Copyright (c) 2026 by Mikael Nousiainen OH3BHX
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

/* Hamlib streaming subsystem — stream lifecycle, read/write, and metadata. */
/* Implements the rig_stream_* frontend API declared in rig.h (the ring buffer */
/* itself lives in stream_ringbuf). */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "stream.h"
#include "stream_ringbuf.h"
#include "hamlib/rig_state.h"
#include "stream_convert.h"
#include "stream_proto.h"
#include "stream_time.h"
#include "cache.h"
#include "misc.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <unistd.h>


/* ------------------------------------------------------------------ */
/* Stream state lifecycle                                              */
/* ------------------------------------------------------------------ */

int rig_stream_state_init(struct rig_stream_state **state)
{
    struct rig_stream_state *ss = calloc(1, sizeof(*ss));

    if (!ss)
    {
        return -1;
    }

    pthread_mutex_init(&ss->stream_mutex, NULL);
    pthread_cond_init(&ss->stream_idle, NULL);
    *state = ss;
    return 0;
}


/* Caller holds stream->ringbuf.lock. Invoke the backend's cooperative
 * cancellation hook at most once on the first terminal transition so late
 * failures cannot touch backend_priv while stream_close() tears it down. */
static void stream_cancel_locked(struct rig_stream *stream)
{
    void (*cancel)(struct rig_stream *) = stream->cancel;
    stream->cancel = NULL;

    if (cancel)
    {
        cancel(stream);
    }
}

/* Quiescent teardown of a single stream that the caller has already removed
 * from the registry. Marks it closing, runs any backend cancel hook, wakes
 * and waits out any blocked rig_stream_read()/rig_stream_wait_write_status()
 * caller, runs the backend close hook (which joins the backend I/O thread),
 * then destroys the ring and condvars and frees the stream. The backend close
 * hook runs with no lock held. */
static int stream_teardown(struct rig_stream_state *ss,
                           struct rig_stream *stream)
{
    if (!stream)
    {
        return RIG_OK;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->active = 0;
    stream->ringbuf.closing = 1;
    stream_cancel_locked(stream);
    stream->write_event_closing = 1;
    pthread_cond_broadcast(&stream->ringbuf.data_available);
    pthread_cond_broadcast(&stream->write_event_available);

    while (stream->blocked_waiters > 0)
    {
        pthread_cond_wait(&stream->quiesced, &stream->ringbuf.lock);
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);

    /* Wait out any in-flight public API call still holding a reference. The
     * stream is already removed from the registry, so stream_guard_enter() can
     * no longer take a new reference; once in_use drains, no thread can touch
     * the ring or the struct and teardown is safe. */
    pthread_mutex_lock(&ss->stream_mutex);

    while (stream->in_use > 0)
    {
        pthread_cond_wait(&ss->stream_idle, &ss->stream_mutex);
    }

    pthread_mutex_unlock(&ss->stream_mutex);

    int ret = RIG_OK;

    /* The state is asked, not the rig: it may be detached from it by now. */
    if (ss->fallback_ops && ss->fallback_ops->stream_close)
    {
        ret = ss->fallback_ops->stream_close(stream->rig, stream);
    }
    else if (stream->rig && stream->rig->caps->stream_close)
    {
        ret = stream->rig->caps->stream_close(stream->rig, stream);
    }

    stream_ringbuf_destroy(&stream->ringbuf);
    stream_write_event_destroy(stream);
    stream_conv_free(stream->conv);
    free(stream);
    return ret;
}


void rig_stream_state_cleanup(struct rig_stream_state *state)
{
    if (!state)
    {
        return;
    }

    /* Close any open streams */
    for (int t = 0; t < RIG_STREAM_TYPE_COUNT; t++)
    {
        for (int i = 0; i < HAMLIB_MAX_STREAMS; i++)
        {
            pthread_mutex_lock(&state->stream_mutex);
            struct rig_stream *s = state->streams[t][i];
            state->streams[t][i] = NULL;
            pthread_mutex_unlock(&state->stream_mutex);

            if (s)
            {
                int ret = stream_teardown(state, s);

                if (ret != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_WARN, "%s: stream close failed: %s\n",
                              __func__, rigerror(ret));
                }
            }
        }
    }

    pthread_cond_destroy(&state->stream_idle);
    pthread_mutex_destroy(&state->stream_mutex);
    free(state->session_caps);
    free(state->fallback_priv);
    free(state);
}


/* ------------------------------------------------------------------ */
/* Helper: default buffer size for a stream type                       */
/* ------------------------------------------------------------------ */

static size_t default_buffer_size(rig_stream_type_t type)
{
    switch (type)
    {
    case RIG_STREAM_TYPE_AUDIO_RX:
    case RIG_STREAM_TYPE_AUDIO_TX:
        return RIG_STREAM_AUDIO_BUF_DEFAULT;

    case RIG_STREAM_TYPE_IQ_RX:
    case RIG_STREAM_TYPE_IQ_TX:
        return RIG_STREAM_IQ_BUF_DEFAULT;

    default:
        return RIG_STREAM_AUDIO_BUF_DEFAULT;
    }
}


/* Resolve fixed-width frame sizing and distinguish opaque codec payloads. */
static int stream_frame_geometry(rig_stream_format_t format, int channels,
                                 int *frame_bytes, int *is_codec)
{
    if (!frame_bytes || !is_codec || channels <= 0)
    {
        return -RIG_EINVAL;
    }

    int sample_size = rig_stream_format_sample_size(format);

    if (sample_size > 0 && channels > INT_MAX / sample_size)
    {
        return -RIG_EINVAL;
    }

    *frame_bytes = sample_size > 0 ? sample_size * channels : 0;
    *is_codec = format != 0 && sample_size == 0;
    return RIG_OK;
}


static int buffer_size_from_config(const struct rig_stream_config *config,
                                   int frame_bytes, size_t *result)
{
    size_t buf_size = config->buffer_bytes;
    unsigned int duration_ms = config->buffer_duration_ms;

    /* With neither buffer field set, audio streams default to a duration at
     * the configured rate and format. Capacity is headroom against consumer
     * scheduling jitter, not added latency: the steady-state fill level is
     * set by the producer/consumer pacing. I/Q keeps its byte default. */
    if (buf_size == 0 && duration_ms == 0
            && (config->type == RIG_STREAM_TYPE_AUDIO_RX
                || config->type == RIG_STREAM_TYPE_AUDIO_TX))
    {
        duration_ms = RIG_STREAM_AUDIO_BUF_DEFAULT_MS;
    }

    if (buf_size == 0 && duration_ms > 0)
    {
        uint64_t bytes_per_second = (uint64_t)config->sample_rate
                                    * (uint64_t)frame_bytes;

        if (bytes_per_second > UINT64_MAX / (uint64_t)duration_ms)
        {
            return -RIG_EINVAL;
        }

        uint64_t bytes = bytes_per_second * (uint64_t)duration_ms / 1000ULL;

        if (bytes == 0)
        {
            bytes = 4096;
        }

        if (bytes > (uint64_t)SIZE_MAX)
        {
            return -RIG_EINVAL;
        }

        buf_size = (size_t)bytes;
    }

    if (buf_size == 0)
    {
        buf_size = default_buffer_size(config->type);
    }

    *result = buf_size;
    return RIG_OK;
}


/* ------------------------------------------------------------------ */
/* Helper: get stream_state from RIG, with NULL check                  */
/* ------------------------------------------------------------------ */

static struct rig_stream_state *get_stream_state(RIG *rig)
{
    if (!rig)
    {
        return NULL;
    }

    return (struct rig_stream_state *)STATE(rig)->stream_state;
}


const struct rig_stream_ops *stream_fallback_ops(RIG *rig)
{
    const struct rig_stream_state *ss = get_stream_state(rig);

    return ss ? ss->fallback_ops : NULL;
}


/* Caller holds stream_mutex. The handle may belong to another rig or
 * be closing, so even its type is unavailable until a slot matches. */
static rig_stream_t **stream_slot_locked(struct rig_stream_state *ss,
        rig_stream_t *stream)
{
    for (int type = 0; type < RIG_STREAM_TYPE_COUNT; ++type)
    {
        for (int i = 0; i < HAMLIB_MAX_STREAMS; ++i)
        {
            if (ss->streams[type][i] == stream)
            {
                return &ss->streams[type][i];
            }
        }
    }

    return NULL;
}

/* Pair each successful entry with stream_guard_leave(). Close removes
 * the slot before waiting for all outstanding references to drain. */
static int stream_guard_enter(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_state *ss = get_stream_state(rig);

    if (!ss)
    {
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&ss->stream_mutex);

    if (!stream_slot_locked(ss, stream) || !stream->active)
    {
        pthread_mutex_unlock(&ss->stream_mutex);
        return -RIG_EINVAL;
    }

    stream->in_use++;
    pthread_mutex_unlock(&ss->stream_mutex);
    return RIG_OK;
}


/* Release the reference taken by stream_guard_enter(); wakes a close that is
 * draining in_use. */
static void stream_guard_leave(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_state *ss = get_stream_state(rig);

    pthread_mutex_lock(&ss->stream_mutex);

    if (--stream->in_use == 0)
    {
        pthread_cond_broadcast(&ss->stream_idle);
    }

    pthread_mutex_unlock(&ss->stream_mutex);
}


/* ------------------------------------------------------------------ */
/* rig_stream_caps_count / rig_stream_caps_at                          */
/* ------------------------------------------------------------------ */

/* Format families reachable from one another via rig_stream_convert.
 * Codec formats (Opus, ...) are transport features, not sample-format
 * conversion, and pass through the derivation untouched. */
#define STREAM_PCM_FORMAT_MASK (RIG_STREAM_FORMAT_PCM_S8  \
                                | RIG_STREAM_FORMAT_PCM_U8  \
                                | RIG_STREAM_FORMAT_PCM_S16 \
                                | RIG_STREAM_FORMAT_PCM_F32)
#define STREAM_IQ_FORMAT_MASK  (RIG_STREAM_FORMAT_IQ_CS8  \
                                | RIG_STREAM_FORMAT_IQ_CU8  \
                                | RIG_STREAM_FORMAT_IQ_CS16 \
                                | RIG_STREAM_FORMAT_IQ_CF32)

#ifdef HAVE_SAMPLERATE
/* Standard rates advertised in the effective set when the resampler is
 * built (bounded by the largest native rate; I/Q strictly below it). */
static const int stream_curated_rates[] =
{
    8000, 11025, 16000, 22050, 24000, 44100, 48000, 96000, 192000, 0
};

/* Largest integer-decimation factor advertised (exact divisions only). */
#define STREAM_MAX_DECIM_FACTOR 10
#endif

#ifdef HAVE_SAMPLERATE
/* Append rate to a 0-terminated list if absent and there is room; the
 * caller adds in priority order, so on overflow the least useful entries
 * (highest decimation factors, added last) are the ones trimmed. */
static void stream_rate_list_add(int *rates, int rate)
{
    int i;

    for (i = 0; i < HAMLIB_MAX_STREAM_RATES - 1 && rates[i] != 0; i++)
    {
        if (rates[i] == rate)
        {
            return;
        }
    }

    if (i < HAMLIB_MAX_STREAM_RATES - 1)
    {
        rates[i] = rate;
        rates[i + 1] = 0;
    }
}

static int stream_rate_list_max(const int *rates)
{
    int max = 0;

    for (int i = 0; i < HAMLIB_MAX_STREAM_RATES && rates[i] != 0; i++)
    {
        if (rates[i] > max)
        {
            max = rates[i];
        }
    }

    return max;
}

static int stream_rate_source(const int *native_rates, int requested_rate,
                              int is_rx);

#endif /* HAVE_SAMPLERATE */

/* Ascending int comparator for caps list sorting (rates and channel
 * counts alike). */
static int stream_rate_cmp(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/* True if count appears in a 0-terminated channel-count list. */
static int chan_in_list(const int *list, int count)
{
    for (int i = 0; i < HAMLIB_MAX_STREAM_CHANNEL_COUNTS && list[i] != 0; i++)
    {
        if (list[i] == count)
        {
            return 1;
        }
    }

    return 0;
}

/* Append count to a 0-terminated list if absent and there is room; the
 * native entries are present before any additions, so an overflow trims
 * only conversion-reachable extras. */
static void chan_list_add(int *list, int count)
{
    int i;

    for (i = 0; i < HAMLIB_MAX_STREAM_CHANNEL_COUNTS - 1 && list[i] != 0; i++)
    {
        if (list[i] == count)
        {
            return;
        }
    }

    if (i < HAMLIB_MAX_STREAM_CHANNEL_COUNTS - 1)
    {
        list[i] = count;
    }
}

/* Widen one backend-declared (native) descriptor into the app-visible
 * derived view: classic fields become the effective set, native_* keeps
 * the hardware truth. Rules per HAMLIB_STREAMING_FORMAT_CONVERSION.md
 * section 3.4. */
static void stream_derive_caps(struct rig_stream_caps *dst,
                               const struct rig_stream_caps *src)
{
    int is_iq = stream_type_is_iq(src->type);

    *dst = *src;

    /* A backend that already declares BOTH views (native_formats set) is
     * serving pre-derived caps — netrigctl relays the server's effective
     * and native sets, and the server's derivation is authoritative
     * because conversion happens there. Pass through verbatim rather
     * than re-deriving effective-of-effective. */
    if (src->native_formats != 0)
    {
        return;
    }

    /* Native view = what the backend declared. */
    dst->native_formats = src->formats;
    memcpy(dst->native_sample_rates, src->sample_rates,
           sizeof(dst->native_sample_rates));
    memcpy(dst->native_channels, src->channels,
           sizeof(dst->native_channels));

    /* Formats: whole family reachable via rig_stream_convert; codec bits
     * pass through as declared. */
    if (src->formats & STREAM_PCM_FORMAT_MASK)
    {
        dst->formats |= STREAM_PCM_FORMAT_MASK;
    }

    if (src->formats & STREAM_IQ_FORMAT_MASK)
    {
        dst->formats |= STREAM_IQ_FORMAT_MASK;
    }

    /* A codec-only entry (no raw-family bits) is served verbatim beyond
     * this point: codec streams are opaque packets that no conversion
     * stage applies to, so the rate/channel widening below would only
     * advertise configurations rig_stream_open() must refuse. */
    if (!(src->formats & (STREAM_PCM_FORMAT_MASK | STREAM_IQ_FORMAT_MASK)))
    {
        return;
    }

    /* Channels: the declared list is exact — counts are never invented.
     * The one exception is the audio mono<->stereo map: when the
     * hardware offers either count of the {1, 2} pair, the other is
     * openable through the frontend's upmix/downmix. I/Q channels are
     * coherent captures and never widen; a backend able to open a
     * subset of its hardware channels declares each openable count
     * explicitly. The native entries are already in the list
     * (whole-struct copy above). */
    if (!is_iq
            && (chan_in_list(src->channels, 1)
                || chan_in_list(src->channels, 2)))
    {
        int n;

        chan_list_add(dst->channels, 1);
        chan_list_add(dst->channels, 2);

        for (n = 0; n < HAMLIB_MAX_STREAM_CHANNEL_COUNTS
                && dst->channels[n] != 0; n++)
        {
        }

        qsort(dst->channels, n, sizeof(int), stream_rate_cmp);
    }

#ifdef HAVE_SAMPLERATE
    /* Rates (resampler built): native, then reachable curated standards,
     * then integer divisions of each native rate (factors 2..10, exact
     * results only) — in that priority order, deduplicated, ascending. This
     * list is discoverability; acceptance at open is rule-based. RX stays
     * bounded by native bandwidth; TX may downsample a higher app rate.
     * Without the resampler the effective rates equal the native rates. */
    {
        int native_max = stream_rate_list_max(src->sample_rates);
        int is_rx = stream_type_is_rx(src->type);
        int n;

        for (int i = 0; stream_curated_rates[i] != 0; i++)
        {
            int r = stream_curated_rates[i];
            int native_rate = stream_rate_source(src->sample_rates, r, is_rx);

            if ((!is_rx || (is_iq ? r < native_max : r <= native_max))
                    && native_rate > 0
                    && stream_conv_rate_supported(native_rate, r))
            {
                stream_rate_list_add(dst->sample_rates, r);
            }
        }

        for (int i = 0; i < HAMLIB_MAX_STREAM_RATES
                && src->sample_rates[i] != 0; i++)
        {
            for (int f = 2; f <= STREAM_MAX_DECIM_FACTOR; f++)
            {
                if (src->sample_rates[i] % f == 0)
                {
                    stream_rate_list_add(dst->sample_rates,
                                         src->sample_rates[i] / f);
                }
            }
        }

        for (n = 0; n < HAMLIB_MAX_STREAM_RATES && dst->sample_rates[n] != 0;
                n++)
        {
        }

        qsort(dst->sample_rates, n, sizeof(int), stream_rate_cmp);
    }
#endif /* HAVE_SAMPLERATE */
}

/* Return the app-visible derived caps array, building or refreshing it
 * under stream_mutex. Before rig_open (no stream state yet) the backend's
 * raw declaration is served unchanged — the derived view, including the
 * native_* fields, is available once the rig is open. */
static const struct rig_stream_caps *stream_served_caps(RIG *rig)
{
    if (!rig || !rig->caps)
    {
        return NULL;
    }

    struct rig_stream_state *ss = get_stream_state(rig);

    if (!ss)
    {
        return rig->caps->stream_caps;
    }

    pthread_mutex_lock(&ss->stream_mutex);

    /* The session's own truth when the backend has published one, otherwise
     * the model declaration. A session-caps backend need not declare any
     * model caps at all (netrigctl's whole capability is per-connection),
     * so only the SELECTED source has to exist. */
    const struct rig_stream_caps *want = ss->session_caps
                                         ? ss->session_caps
                                         : rig->caps->stream_caps;

    if (want == NULL)
    {
        pthread_mutex_unlock(&ss->stream_mutex);
        return NULL;
    }

    if (ss->derived_src != want)
    {
        const struct rig_stream_caps *src = want;

        memset(ss->derived_caps, 0, sizeof(ss->derived_caps));

        for (int i = 0; i < HAMLIB_MAX_STREAM_CAPS; i++)
        {
            if (src[i].formats == 0)
            {
                break;  /* 0-terminated */
            }

            stream_derive_caps(&ss->derived_caps[i], &src[i]);
        }

        ss->derived_src = src;
    }

    pthread_mutex_unlock(&ss->stream_mutex);
    return ss->derived_caps;
}


int stream_set_session_caps(RIG *rig, const struct rig_stream_caps *caps,
                            int count)
{
    struct rig_stream_state *ss;
    int i;

    if (!rig || !rig->caps)
    {
        return -RIG_EINVAL;
    }

    if (caps && (count < 0 || count > HAMLIB_MAX_STREAM_CAPS))
    {
        return -RIG_EINVAL;
    }

    ss = get_stream_state(rig);

    if (!ss)
    {
        /* A backend may clear its caps after rig_close detached the state. */
        if (!caps || count == 0)
        {
            return RIG_OK;
        }

        /* Backends may publish before the frontend initializes the state. */
        if (rig_stream_state_init((struct rig_stream_state **)
                                  &STATE(rig)->stream_state) != 0)
        {
            return -RIG_ENOMEM;
        }

        ss = get_stream_state(rig);
    }

    pthread_mutex_lock(&ss->stream_mutex);

    if (caps == NULL || count == 0)
    {
        free(ss->session_caps);
        ss->session_caps = NULL;
    }
    else
    {
        if (ss->session_caps == NULL)
        {
            /* Only a backend that negotiates per connection pays for this,
             * and rig_stream_state is allocated for every rig. */
            ss->session_caps = calloc(HAMLIB_MAX_STREAM_CAPS,
                                      sizeof(*ss->session_caps));

            if (ss->session_caps == NULL)
            {
                pthread_mutex_unlock(&ss->stream_mutex);
                return -RIG_ENOMEM;
            }
        }

        memset(ss->session_caps, 0,
               HAMLIB_MAX_STREAM_CAPS * sizeof(*ss->session_caps));

        for (i = 0; i < count; i++)
        {
            ss->session_caps[i] = caps[i];
        }

        /* A full-length array has no formats == 0 terminator. Readers
         * also stop at HAMLIB_MAX_STREAM_CAPS. */
    }

    /* The derived view is rebuilt on the next query rather than compared by
     * source pointer: republishing into the same array would otherwise go
     * unnoticed. */
    ss->derived_src = NULL;

    pthread_mutex_unlock(&ss->stream_mutex);
    return RIG_OK;
}


int HAMLIB_API rig_stream_caps_count(RIG *rig)
{
    const struct rig_stream_caps *src = stream_served_caps(rig);
    int count = 0;

    if (!src)
    {
        return 0;
    }

    for (int i = 0; i < HAMLIB_MAX_STREAM_CAPS; i++)
    {
        if (src[i].formats == 0)
        {
            break;  /* 0-terminated */
        }

        count++;
    }

    return count;
}

const struct rig_stream_caps *HAMLIB_API rig_stream_caps_at(RIG *rig,
        int index)
{
    const struct rig_stream_caps *src = stream_served_caps(rig);

    if (!src || index < 0 || index >= HAMLIB_MAX_STREAM_CAPS)
    {
        return NULL;
    }

    if (src[index].formats == 0)
    {
        return NULL;  /* at or past the 0-terminator */
    }

    return &src[index];
}


/* ------------------------------------------------------------------ */
/* rig_stream_config_alloc / rig_stream_config_free                    */
/* ------------------------------------------------------------------ */

struct rig_stream_config *HAMLIB_API rig_stream_config_alloc(void)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    struct rig_stream_config *config =
        calloc(1, sizeof(struct rig_stream_config));

    if (config)
    {
        config->struct_size = sizeof(struct rig_stream_config);
    }

    return config;
}

void HAMLIB_API rig_stream_config_free(struct rig_stream_config *config)
{
    free(config);
}


/* ------------------------------------------------------------------ */
/* rig_stream_open                                                     */
/* ------------------------------------------------------------------ */

/* Return the backend's stream caps entry for a stream type, or NULL if the
 * type is not offered. */
/* The backend-authored capability source for this rig: the session
 * publication when one exists, else the model declaration. This is the
 * open-time resolution input; stream_served_caps() derives the
 * app-visible view from the same source, so acceptance and advertisement
 * cannot disagree. Session entries keep their authored form here — a
 * local backend's entries resolve rule-based with a conversion pipeline,
 * a relay's pre-derived entries resolve delegated. */
static const struct rig_stream_caps *stream_source_caps(RIG *rig)
{
    struct rig_stream_state *ss = get_stream_state(rig);

    if (ss)
    {
        pthread_mutex_lock(&ss->stream_mutex);
        const struct rig_stream_caps *sc = ss->session_caps;
        pthread_mutex_unlock(&ss->stream_mutex);

        if (sc)
        {
            return sc;
        }
    }

    return rig->caps->stream_caps;
}

static const struct rig_stream_caps *find_stream_caps(RIG *rig,
        rig_stream_type_t type)
{
    const struct rig_stream_caps *caps_arr = stream_source_caps(rig);

    for (int i = 0; caps_arr && i < HAMLIB_MAX_STREAM_CAPS; i++)
    {
        if (caps_arr[i].formats == 0)
        {
            break;
        }

        if (caps_arr[i].type == type)
        {
            return &caps_arr[i];
        }
    }

    return NULL;
}


/* Check a requested config's format, sample rate and channel count against a
 * backend caps entry. Returns RIG_OK or -RIG_EINVAL. */
/* True if rate appears in a 0-terminated rate list. */
static int rate_in_list(const int *rates, int rate)
{
    for (int i = 0; i < HAMLIB_MAX_STREAM_RATES && rates[i] != 0; i++)
    {
        if (rates[i] == rate)
        {
            return 1;
        }
    }

    return 0;
}

/* True if rate appears in the caps' 0-terminated native list. */
static int caps_rate_native(const struct rig_stream_caps *caps, int rate)
{
    return rate_in_list(caps->sample_rates, rate);
}

#ifdef HAVE_SAMPLERATE
/* Prefer the smallest native rate at or above the request. TX may instead
 * use the largest native rate below it, preserving the most bandwidth. */
static int stream_rate_source(const int *native_rates, int requested_rate,
                              int is_rx)
{
    int best = 0;
    int largest = 0;

    for (int i = 0; i < HAMLIB_MAX_STREAM_RATES
            && native_rates[i] != 0; i++)
    {
        int rate = native_rates[i];

        if (rate > largest) { largest = rate; }

        if (rate >= requested_rate && (best == 0 || rate < best))
        {
            best = rate;
        }
    }

    return best ? best : is_rx ? 0 : largest;
}
#endif


/* Resolution for a pre-derived caps entry (native_formats set — a relaying
 * backend such as netrigctl): conversion happens on the far side of the
 * backend (the server), so the local backend runs at the requested config
 * verbatim and no local pipeline is installed. Acceptance is membership in
 * the relayed EFFECTIVE sets — the server's advertisement is authoritative
 * for what it will serve. The conversion stages are computed against the
 * relayed NATIVE view so the indicator is correct immediately (the relaying
 * backend overrides it with the server-reported value after open). */
static int resolve_delegated_source(const struct rig_stream_config *config,
                                    const struct rig_stream_caps *caps,
                                    int *conversions)
{
    int conv = RIG_STREAM_CONV_NONE;

    if (!(config->format & caps->formats))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: format 0x%x not in the relayed effective set 0x%x\n",
                  __func__, config->format, caps->formats);
        return -RIG_EINVAL;
    }

    if (!(config->format & caps->native_formats))
    {
        conv |= RIG_STREAM_CONV_FORMAT;
    }

    /* Codec formats are native-only on the far side too: same rule as
     * resolve_stream_source(), against the relayed native view. */
    if (!(config->format & (STREAM_PCM_FORMAT_MASK | STREAM_IQ_FORMAT_MASK)))
    {
        if (!rate_in_list(caps->native_sample_rates, config->sample_rate))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: codec format 0x%x requires a native rate "
                      "(got %d)\n",
                      __func__, config->format, config->sample_rate);
            return -RIG_EINVAL;
        }

        if (caps->native_channels[0] != 0
                && !chan_in_list(caps->native_channels, config->channels))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: codec format 0x%x requires a native channel "
                      "count (got %d)\n",
                      __func__, config->format, config->channels);
            return -RIG_EINVAL;
        }

        *conversions = RIG_STREAM_CONV_NONE;
        return RIG_OK;
    }

    if (!rate_in_list(caps->sample_rates, config->sample_rate))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: rate %d not offered by the relayed effective set\n",
                  __func__, config->sample_rate);
        return -RIG_EINVAL;
    }

    if (!rate_in_list(caps->native_sample_rates, config->sample_rate))
    {
        conv |= RIG_STREAM_CONV_RATE;
    }

    if (caps->channels[0] != 0
            && !chan_in_list(caps->channels, config->channels))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: channels %d not in the relayed effective list\n",
                  __func__, config->channels);
        return -RIG_EINVAL;
    }

    if (caps->native_channels[0] != 0
            && !chan_in_list(caps->native_channels, config->channels))
    {
        conv |= RIG_STREAM_CONV_CHANNELS;
    }

    *conversions = conv;
    return RIG_OK;
}


/* Validate the requested config against the backend's native caps under
 * the effective-set acceptance rules (design: HAMLIB_STREAMING_FORMAT_
 * CONVERSION.md section 3.4) and resolve the native SOURCE the backend
 * will run at. On success, *backend_cfg holds the request with format /
 * sample_rate / channels replaced by the selected native values, and
 * *conversions the RIG_STREAM_CONV_* stages that requires.
 * Returns -RIG_EINVAL when the request is outside the effective set. */
static int resolve_stream_source(const struct rig_stream_config *config,
                                 const struct rig_stream_caps *caps,
                                 struct rig_stream_config *backend_cfg,
                                 int *conversions)
{
    int is_iq = stream_type_is_iq(config->type);
    rig_stream_format_t family = is_iq ? STREAM_IQ_FORMAT_MASK
                                 : STREAM_PCM_FORMAT_MASK;
    int conv = RIG_STREAM_CONV_NONE;

    *backend_cfg = *config;
    *conversions = RIG_STREAM_CONV_NONE;

    /* A stream needs a concrete rate and channel count; zero or negative
     * values would otherwise reach downstream divisions (rate-derived timing,
     * per-channel sizing) as a divide-by-zero. */
    if (config->sample_rate <= 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: sample rate must be positive (got %d)\n",
                  __func__, config->sample_rate);
        return -RIG_EINVAL;
    }

    if (config->channels <= 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: channel count must be positive (got %d)\n",
                  __func__, config->channels);
        return -RIG_EINVAL;
    }

    /* The requested format must be exactly one format bit. A multi-bit
     * value would otherwise resolve to sample_size 0, silently degrading
     * the stream to compressed handling. */
    if (config->format == 0
            || (config->format & (config->format - 1)) != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: format 0x%x is not a single format\n",
                  __func__, config->format);
        return -RIG_EINVAL;
    }

    /* Pre-derived entry: the relaying backend's far side converts;
     * backend_cfg stays equal to the request. */
    if (caps->native_formats != 0)
    {
        return resolve_delegated_source(config, caps, conversions);
    }

    /* Format: native, or reachable within the family via conversion.
     * Codec formats (outside the family masks) must be native. */
    if (!(config->format & caps->formats))
    {
        if (!(config->format & family) || !(caps->formats & family))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: format 0x%x not reachable from native 0x%x\n",
                      __func__, config->format, caps->formats);
            return -RIG_EINVAL;
        }

        /* Source preference: the float format (lossless staging), then
         * S16, then whatever the hardware has. */
        rig_stream_format_t f32 = is_iq ? RIG_STREAM_FORMAT_IQ_CF32
                                  : RIG_STREAM_FORMAT_PCM_F32;
        rig_stream_format_t s16 = is_iq ? RIG_STREAM_FORMAT_IQ_CS16
                                  : RIG_STREAM_FORMAT_PCM_S16;

        if (caps->formats & f32)
        {
            backend_cfg->format = f32;
        }
        else if (caps->formats & s16)
        {
            backend_cfg->format = s16;
        }
        else
        {
            rig_stream_format_t avail = caps->formats & family;
            backend_cfg->format = avail & ~(avail - 1);  /* lowest set bit */
        }

        conv |= RIG_STREAM_CONV_FORMAT;
    }

    /* Codec (compressed) formats are opaque packet streams, not raw
     * samples: no stage of the conversion pipeline applies to them. The
     * whole config must match the native declaration. Keyed on the family
     * masks so any codec bit — present or future — takes this path. */
    if (!(config->format & (STREAM_PCM_FORMAT_MASK | STREAM_IQ_FORMAT_MASK)))
    {
        if (!caps_rate_native(caps, config->sample_rate))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: codec format 0x%x requires a native rate "
                      "(got %d)\n",
                      __func__, config->format, config->sample_rate);
            return -RIG_EINVAL;
        }

        if (caps->channels[0] != 0
                && !chan_in_list(caps->channels, config->channels))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: codec format 0x%x requires a native channel "
                      "count (got %d)\n",
                      __func__, config->format, config->channels);
            return -RIG_EINVAL;
        }

        return RIG_OK;    /* conv stays RIG_STREAM_CONV_NONE */
    }

    /* RX cannot acquire bandwidth above the native ceiling. TX can submit
     * a higher-rate waveform for downsampling to the backend's rate. */
    if (!caps_rate_native(caps, config->sample_rate))
    {
#ifdef HAVE_SAMPLERATE
        int src_rate = stream_rate_source(caps->sample_rates,
                                          config->sample_rate,
                                          stream_type_is_rx(config->type));

        if (src_rate <= 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: rate %d exceeds the largest native rate\n",
                      __func__, config->sample_rate);
            return -RIG_EINVAL;
        }

        if (!stream_conv_rate_supported(src_rate, config->sample_rate))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: rate conversion %d <-> %d exceeds the "
                      "resampler ratio limit\n",
                      __func__, config->sample_rate, src_rate);
            return -RIG_EINVAL;
        }

        backend_cfg->sample_rate = src_rate;
        conv |= RIG_STREAM_CONV_RATE;
#else
        rig_debug(RIG_DEBUG_ERR,
                  "%s: sample rate %d not native and resampling is not "
                  "built in\n", __func__, config->sample_rate);
        return -RIG_EINVAL;
#endif
    }

    /* Channels: a count in the native list passes through untouched. The
     * only conversion is the audio mono<->stereo map between the {1, 2}
     * pair; any other count is outside the effective set — the declared
     * list is exact and gaps are never filled. */
    if (caps->channels[0] != 0
            && !chan_in_list(caps->channels, config->channels))
    {
        if (!is_iq && config->channels == 2
                && chan_in_list(caps->channels, 1))
        {
            backend_cfg->channels = 1;                   /* mono upmix */
        }
        else if (!is_iq && config->channels == 1
                 && chan_in_list(caps->channels, 2))
        {
            backend_cfg->channels = 2;                   /* stereo downmix */
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: channels %d not in the native count list\n",
                      __func__, config->channels);
            return -RIG_EINVAL;
        }

        conv |= RIG_STREAM_CONV_CHANNELS;
    }

    *conversions = conv;
    return RIG_OK;
}


/* Resolve the staleness-watchdog thresholds for a new stream: per-stream config
 * wins, then the rig-level conf default, then the built-in default. coarse must
 * not exceed invalidate — clamped with a warning. */
static void resolve_stale_thresholds(RIG *rig,
                                     const struct rig_stream_config *config,
                                     struct rig_stream *s)
{
    struct rig_state *rs = STATE(rig);

    s->stale_coarse_ms = config->time_stale_coarse_ms
                         ? config->time_stale_coarse_ms
                         : (rs->stream_time_stale_coarse_ms
                            ? rs->stream_time_stale_coarse_ms
                            : RIG_STREAM_STALE_COARSE_DEFAULT_MS);
    s->stale_invalidate_ms = config->time_stale_invalidate_ms
                             ? config->time_stale_invalidate_ms
                             : (rs->stream_time_stale_invalidate_ms
                                ? rs->stream_time_stale_invalidate_ms
                                : RIG_STREAM_STALE_INVALIDATE_DEFAULT_MS);

    if (s->stale_coarse_ms > s->stale_invalidate_ms)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: time_stale_coarse (%u ms) > invalidate (%u ms); "
                  "clamping coarse\n", __func__,
                  s->stale_coarse_ms, s->stale_invalidate_ms);
        s->stale_coarse_ms = s->stale_invalidate_ms;
    }
}


int HAMLIB_API rig_stream_open(RIG *rig,
                               const struct rig_stream_config *caller,
                               rig_stream_t **stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !caller || !stream)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: null rig, config, or stream pointer\n",
                  __func__);
        return -RIG_EINVAL;
    }

    struct rig_stream_config normalized = { 0 };
    size_t size = caller->struct_size;

    if (size > sizeof(normalized))
    {
        size = sizeof(normalized);
    }

    size_t offset = offsetof(struct rig_stream_config, buffer_bytes);

    /* After channels, only buffer_bytes can span two 32-bit words. */
    if (size < offsetof(struct rig_stream_config, frame_samples)
            || size % sizeof(uint32_t) != 0
            || (size > offset && size < offset + sizeof(normalized.buffer_bytes)))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid config size %zu\n", __func__, size);
        return -RIG_EINVAL;
    }

    memcpy(&normalized, caller, size);
    normalized.struct_size = sizeof(normalized);
#if SIZE_MAX > UINT32_MAX
    normalized._reserved = 0;
#endif
    const struct rig_stream_config *config = &normalized;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: type=%d format=0x%x rate=%u\n",
              __func__, config->type, config->format, config->sample_rate);

    if (config->type >= RIG_STREAM_TYPE_COUNT)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid stream type %d\n",
                  __func__, config->type);
        return -RIG_EINVAL;
    }

    if (!STREAM_OP(rig, stream_open) || !STREAM_OP(rig, stream_close))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: streaming requires open and close hooks\n",
                  __func__);
        return -RIG_ENIMPL;
    }

    /* Validate format against capabilities */
    const struct rig_stream_caps *found_caps = find_stream_caps(rig,
        config->type);

    if (!found_caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no caps found for stream type %d\n",
                  __func__, config->type);
        return -RIG_EINVAL;
    }

    struct rig_stream_config backend_cfg;
    int conversions = RIG_STREAM_CONV_NONE;
    int cfg_ret = resolve_stream_source(config, found_caps, &backend_cfg,
                                        &conversions);

    if (cfg_ret != RIG_OK)
    {
        return cfg_ret;
    }

    /* The request is servable, but only through conversion: a client that
     * demanded a native stream gets a distinct refusal (-RIG_ENAVAIL, vs
     * -RIG_EINVAL for the outright impossible). Only the stages listed in
     * require_native are refused; the rest are converted as usual, so a
     * client can demand a native sample rate and still take a format
     * conversion. */
    {
        uint32_t refused = (uint32_t)conversions & config->require_native;

        if (refused != RIG_STREAM_CONV_NONE)
        {
            char convbuf[64];

            stream_conversions_str((int)refused, convbuf, sizeof(convbuf));
            rig_debug(RIG_DEBUG_ERR,
                      "%s: request needs conversion stage(s) %s (0x%x), which "
                      "require_native (0x%x) demands natively\n",
                      __func__, convbuf, (unsigned)refused,
                      (unsigned)config->require_native);
            return -RIG_ENAVAIL;
        }
    }

    /* The ring buffer holds the consumer's format: the client's request on
     * RX, the backend-native side on TX. Validate all derived sizes before
     * allocating conversion state or consuming a stream ID. */
    int is_rx = stream_type_is_rx(config->type);
    const struct rig_stream_config *ring_cfg = is_rx ? config : &backend_cfg;
    int frame_bytes;
    int is_codec;
    int geometry_ret = stream_frame_geometry(ring_cfg->format,
        ring_cfg->channels, &frame_bytes, &is_codec);

    if (geometry_ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: stream frame geometry exceeds supported limits\n",
                  __func__);
        return geometry_ret;
    }

    int max_payload = stream_max_payload_from_mtu(config->mtu, frame_bytes);
    size_t buf_size;

    /* Codec rings hold framed records: budget one maximum-size record per
     * 10 ms, the shortest assumed codec cadence, rather than PCM bytes. */
    if (is_codec && ring_cfg->buffer_bytes == 0)
    {
        unsigned int dur_ms = ring_cfg->buffer_duration_ms > 0
                              ? ring_cfg->buffer_duration_ms
                              : RIG_STREAM_AUDIO_BUF_DEFAULT_MS;
        uint64_t slots = ((uint64_t)dur_ms + 9ULL) / 10ULL;
        size_t slot_bytes = (size_t)max_payload + STREAM_CODEC_REC_HDR_SIZE;

        if (slots > SIZE_MAX / slot_bytes)
        {
            return -RIG_EINVAL;
        }

        buf_size = (size_t)slots * slot_bytes;

        if (buf_size < 4096)
        {
            buf_size = 4096;
        }
    }
    else
    {
        int size_ret = buffer_size_from_config(ring_cfg, frame_bytes,
                                               &buf_size);

        if (size_ret != RIG_OK)
        {
            return size_ret;
        }
    }

    if (!is_codec && frame_bytes > 0 && buf_size < (size_t)frame_bytes)
    {
        /* A raw-sample ring must hold at least one complete frame. */
        buf_size = (size_t)frame_bytes;
    }

    if (buf_size > STREAM_RINGBUF_MAX_CAPACITY)
    {
        return -RIG_EINVAL;
    }

    struct rig_stream_state *ss = get_stream_state(rig);

    if (!ss)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no stream state on rig\n", __func__);
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&ss->stream_mutex);

    /* Enforce max concurrent streams of this type (per backend caps). */
    {
        int active = 0;
        int limit = found_caps->max_streams;

        if (limit <= 0)
        {
            limit = 1;
        }

        for (int i = 0; i < HAMLIB_MAX_STREAMS; i++)
        {
            if (ss->streams[config->type][i] != NULL)
            {
                active++;
            }
        }

        if (active >= limit)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: max_streams=%d reached for type %d\n",
                      __func__, limit, config->type);
            pthread_mutex_unlock(&ss->stream_mutex);
            return -RIG_EINVAL;
        }
    }

    /* Find a free slot */
    int slot = -1;

    for (int i = 0; i < HAMLIB_MAX_STREAMS; i++)
    {
        if (ss->streams[config->type][i] == NULL)
        {
            slot = i;
            break;
        }
    }

    if (slot < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no free stream slots for type %d\n",
                  __func__, config->type);
        pthread_mutex_unlock(&ss->stream_mutex);
        return -RIG_EINVAL;
    }

    /* Allocate and initialize stream handle */
    struct rig_stream *s = calloc(1, sizeof(*s));

    if (!s)
    {
        pthread_mutex_unlock(&ss->stream_mutex);
        return -RIG_ENOMEM;
    }

    s->type = config->type;
    s->config = normalized;
    s->id = ss->stream_next_id[config->type]++;

    /* The backend runs at the resolved native source; equal to the request
     * on a native stream. backend_cfg is a full struct copy of the request
     * with format/rate/channels replaced, so backends read it directly. */
    s->backend_config = backend_cfg;
    s->conversions = conversions;

    /* Bytes per frame for producer-index accounting; 0 for compressed
     * formats. A codec (compressed) stream's ring carries length-prefixed
     * codec-frame records instead of raw bytes; its producer index is the
     * decoded-sample position accumulated from frame durations. */
    s->frame_bytes = frame_bytes;
    s->is_codec = is_codec;

    /* Effective sender payload budget from the configured (clamped) MTU. */
    s->max_payload = max_payload;

    s->caps_flags = found_caps->caps_flags;
    s->tx_horizon_ms = found_caps->tx_schedule_horizon_ms;

    resolve_stale_thresholds(rig, config, s);

    /* Conversion pipeline: producer side of the ring — backend->request
     * for RX, request->backend for TX. A pre-derived caps entry delegates
     * the conversion to the backend's far side (the stages are still
     * reported), so no local pipeline is installed for it. */
    if (conversions != RIG_STREAM_CONV_NONE && found_caps->native_formats == 0)
    {
        int is_iq = stream_type_is_iq(config->type);
        int quality = stream_resample_quality(rig);
        const struct rig_stream_config *src_cfg = is_rx ? &backend_cfg
                : config;
        const struct rig_stream_config *dst_cfg = is_rx ? config
                : &backend_cfg;
        int conv_ret = stream_conv_init(&s->conv,
                                        src_cfg->format,
                                        src_cfg->sample_rate,
                                        src_cfg->channels,
                                        dst_cfg->format,
                                        dst_cfg->sample_rate,
                                        dst_cfg->channels, is_iq, quality);

        if (conv_ret != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: conversion pipeline init failed (0x%x)\n",
                      __func__, conversions);
            free(s);
            pthread_mutex_unlock(&ss->stream_mutex);
            return conv_ret;
        }
    }

    if (stream_ringbuf_init(&s->ringbuf, buf_size) != 0)
    {
        stream_conv_free(s->conv);
        free(s);
        pthread_mutex_unlock(&ss->stream_mutex);
        return -RIG_ENOMEM;
    }

    /* Write-status and close-rendezvous condvars share ringbuf.lock. */
    stream_write_event_init(s);

    s->rig = rig;
    s->active = 1;

    /* Reserve the slot and release the registry lock before the backend hook:
     * stream_open may block (network handshake) or open a companion stream, so
     * it must not run holding the rig-wide stream_mutex. The reserved slot is
     * unreachable to readers until *stream is published on success. */
    ss->streams[config->type][slot] = s;
    pthread_mutex_unlock(&ss->stream_mutex);

    int ret = STREAM_OP(rig, stream_open)(rig, s);

    if (ret != RIG_OK)
    {
        pthread_mutex_lock(&ss->stream_mutex);
        ss->streams[config->type][slot] = NULL;
        pthread_mutex_unlock(&ss->stream_mutex);

        s->active = 0;
        stream_ringbuf_destroy(&s->ringbuf);
        stream_write_event_destroy(s);
        stream_conv_free(s->conv);
        free(s);
        return ret;
    }

    *stream = s;
    return RIG_OK;
}


/* ------------------------------------------------------------------ */
/* Backend-facing produce path                                         */
/* ------------------------------------------------------------------ */

static size_t conv_ring_sink(void *ctx, const void *buf, size_t len)
{
    struct rig_stream *s = ctx;

    stream_ringbuf_write(&s->ringbuf, buf, len);

    /* The overwrite ring consumes the full producer span even when only its
     * last capacity bytes remain readable. */
    return len;
}

static size_t conv_tx_ring_sink_locked(void *ctx, const void *buf, size_t len)
{
    struct rig_stream *s = ctx;

    return stream_ringbuf_write_bounded_locked(&s->ringbuf, buf, len,
            (size_t)s->frame_bytes);
}

size_t stream_backend_write(struct rig_stream *stream, const void *buf,
                            size_t bytes)
{
    if (!stream || !buf)
    {
        return 0;
    }

    if (stream->is_codec)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: codec stream requires stream_backend_write_frame()\n",
                  __func__);
        return 0;
    }

    /* A failed stream's source is gone by definition: nothing produced after
     * the failure is accepted, so readers can drain to the end and see
     * -RIG_EIO even from a producer that has not stopped yet. */
    if (stream_is_failed(stream))
    {
        return 0;
    }

    if (!stream->conv)
    {
        return stream_ringbuf_write(&stream->ringbuf, buf, bytes);
    }

    ssize_t n = stream_conv_process(stream->conv, buf, bytes,
                                    conv_ring_sink, stream);

    return n < 0 ? 0 : (size_t)n;
}


/* ------------------------------------------------------------------ */
/* Codec-frame records (see STREAM_CODEC_REC_HDR_SIZE in stream.h)     */
/* ------------------------------------------------------------------ */

static void codec_rec_pack(uint8_t *hdr, uint16_t len, uint16_t duration,
                           uint64_t start_index)
{
    memcpy(hdr, &len, 2);
    memcpy(hdr + 2, &duration, 2);
    memcpy(hdr + 4, &start_index, 8);
}

static void codec_rec_unpack(const uint8_t *hdr, uint16_t *len,
                             uint16_t *duration, uint64_t *start_index)
{
    memcpy(len, hdr, 2);
    memcpy(duration, hdr + 2, 2);
    memcpy(start_index, hdr + 4, 8);
}

/* Shared produce core: validate and enqueue one codec frame atomically.
 * have_index selects an explicit start index over the accumulator.
 * account_drop: 1 = a full ring drops the frame permanently (RX producer;
 * overrun + dropped-sample accounting, index advances over the hole);
 * 0 = a full ring is a transient failure the caller will retry (TX app
 * write; nothing accounted, index unchanged). Returns len, 0 when the
 * ring is full, or a negative error. */
static ssize_t codec_produce(struct rig_stream *stream, const void *buf,
                             size_t len, uint32_t duration_samples,
                             int have_index, uint64_t start_index,
                             int account_drop,
                             struct rig_stream_tx_target *target)
{
    if (!stream || !buf)
    {
        return -RIG_EINVAL;
    }

    if (!stream->is_codec)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: not a codec stream\n", __func__);
        return -RIG_EINVAL;
    }

    if (len == 0 || len > (size_t)stream->max_payload || len > UINT16_MAX
            || duration_samples > UINT16_MAX)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: codec frame len %zu / duration %u outside limits "
                  "(max_payload %d)\n", __func__, len,
                  (unsigned)duration_samples, stream->max_payload);
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);

    if (stream->ringbuf.closing)
    {
        pthread_mutex_unlock(&stream->ringbuf.lock);
        return account_drop ? 0 : -RIG_ENAVAIL;
    }

    if (!account_drop && stream->ringbuf.failed)
    {
        pthread_mutex_unlock(&stream->ringbuf.lock);
        return -RIG_EIO;
    }

    uint64_t idx = have_index ? start_index : stream->codec_pos;

    /* Muted RX producer: discard, but keep the index advancing so the
     * position stays truthful when unmuted. */
    if (stream->muted)
    {
        stream->codec_pos = idx + duration_samples;
        pthread_mutex_unlock(&stream->ringbuf.lock);
        return (ssize_t)len;
    }

    uint8_t hdr[STREAM_CODEC_REC_HDR_SIZE];
    size_t stored;

    codec_rec_pack(hdr, (uint16_t)len, (uint16_t)duration_samples, idx);

    /* Readers must observe the frame and its accounting together. */
    stored = stream_ringbuf_write_record_locked(&stream->ringbuf,
        hdr, sizeof(hdr), buf, len);

    if (stored == 0 && !account_drop)
    {
        /* Transient full for a retrying caller: no accounting, no index
         * movement. */
        pthread_mutex_unlock(&stream->ringbuf.lock);
        return 0;
    }

    if (stored == 0)
    {
        /* Drop-newest: the frame never entered the ring. The producer is
         * authoritative for the dropped-sample total (the consume-side
         * overrun attribution is suppressed for codec streams — the hole
         * sits AFTER the stored records, so the announced-skip mechanism
         * would double count). The index advance below exposes the hole
         * to the consumer as a start-index jump. */
        stream->ringbuf.overrun_count++;
        stream->pending_drop_flags |= RIG_STREAM_DROP_OVERRUN;
        stream->dropped_samples_overrun += duration_samples;
    }

    if (stored != 0)
    {
        stream->codec_frames++;

        if (target)
        {
            target->sample_index = idx;
            stream_push_tx_target_locked(stream, target);
        }
    }

    stream->codec_pos = idx + duration_samples;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    return stored == 0 ? 0 : (ssize_t)len;
}

ssize_t stream_backend_write_frame(struct rig_stream *stream,
                                   const void *buf, size_t len,
                                   uint32_t duration_samples)
{
    /* As stream_backend_write(): nothing enters a failed stream. */
    if (stream && stream_is_failed(stream))
    {
        return 0;
    }

    return codec_produce(stream, buf, len, duration_samples, 0, 0, 1, NULL);
}

ssize_t stream_backend_write_frame_indexed(struct rig_stream *stream,
                                           const void *buf, size_t len,
                                           uint32_t duration_samples,
                                           uint64_t start_index)
{
    if (stream && stream_is_failed(stream))
    {
        return 0;
    }

    return codec_produce(stream, buf, len, duration_samples, 1, start_index,
                         1, NULL);
}

/* Dequeue one whole codec-frame record under a single lock hold. cap too
 * small for the next frame leaves the record unconsumed. */
static int codec_consume_locked(struct rig_stream *stream, void *buf,
                                size_t cap, size_t *len,
                                uint32_t *duration_samples,
                                uint64_t *start_index)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    uint8_t hdr[STREAM_CODEC_REC_HDR_SIZE];
    uint16_t rlen, rdur;
    uint64_t ridx;

    /* Records are written atomically, so a non-empty codec ring always
     * holds at least one whole record. */
    if (stream_ringbuf_peek_locked(rb, hdr, sizeof(hdr)) != sizeof(hdr))
    {
        return -RIG_EPROTO;   /* ring corrupted — cannot happen by design */
    }

    codec_rec_unpack(hdr, &rlen, &rdur, &ridx);

    if ((size_t)rlen > cap)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: buffer %zu too small for codec frame %u "
                  "(rig_stream_get_max_payload() bytes always suffice)\n",
                  __func__, cap, (unsigned)rlen);
        return -RIG_EINVAL;
    }

    stream_ringbuf_consume_locked(rb, hdr, sizeof(hdr));
    stream_ringbuf_consume_locked(rb, buf, rlen);

    *len = rlen;

    if (duration_samples)
    {
        *duration_samples = rdur;
    }

    if (start_index)
    {
        *start_index = ridx;
    }

    return RIG_OK;
}

int stream_backend_read_frame(struct rig_stream *stream, void *buf,
                              size_t cap, size_t *len,
                              uint32_t *duration_samples,
                              uint64_t *start_index, int timeout_ms)
{
    if (!stream || !buf || !len || !stream->is_codec)
    {
        return -RIG_EINVAL;
    }

    struct rig_stream_ringbuf *rb = &stream->ringbuf;

    *len = 0;
    pthread_mutex_lock(&rb->lock);

    if (stream_ringbuf_wait_data_locked(rb, timeout_ms) < 0)
    {
        /* A dead application-side producer is not a late one. */
        int ret = (rb->failed && !rb->closing) ? -RIG_EIO : -RIG_ETIMEOUT;

        pthread_mutex_unlock(&rb->lock);
        return ret;
    }

    int ret = codec_consume_locked(stream, buf, cap, len,
                                   duration_samples, start_index);
    pthread_mutex_unlock(&rb->lock);

    return ret;
}

/* Resolve the resampler quality for new conversion pipelines on this rig:
 * the stream_resample_quality conf token (stored as RIG_RESAMPLE_* + 1),
 * or the built-in default when unset. */
int stream_resample_quality(RIG *rig)
{
    struct rig_state *rs = rig ? STATE(rig) : NULL;

    if (rs && rs->stream_resample_quality > 0)
    {
        return rs->stream_resample_quality - 1;
    }

    return RIG_RESAMPLE_MEDIUM;
}

uint64_t stream_scale_backend_samples(const struct rig_stream *stream,
                                      uint64_t samples)
{
    if (!stream || !stream->conv
            || stream->backend_config.sample_rate == stream->config.sample_rate
            || stream->backend_config.sample_rate <= 0)
    {
        return samples;
    }

    /* Backend (native-rate) domain -> ring (client-rate) domain. Only RX
     * streams have backend-side producers pushing counts; TX accounting
     * already runs in the native ring domain. */
    return samples * (uint64_t)stream->config.sample_rate
           / (uint64_t)stream->backend_config.sample_rate;
}


/* ------------------------------------------------------------------ */
/* rig_stream_close                                                    */
/* ------------------------------------------------------------------ */

int HAMLIB_API rig_stream_close(RIG *rig, rig_stream_t *stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream)
    {
        return -RIG_EINVAL;
    }

    struct rig_stream_state *ss = get_stream_state(rig);

    if (!ss)
    {
        return -RIG_EINVAL;
    }

    /* Remove from the active table under the registry lock, then tear down
     * with no lock held: the backend close hook may block joining its I/O
     * thread, and a blocked reader/waiter must be able to re-acquire the ring
     * lock to observe the closing flag and exit. */
    pthread_mutex_lock(&ss->stream_mutex);

    rig_stream_t **slot = stream_slot_locked(ss, stream);

    if (!slot)
    {
        pthread_mutex_unlock(&ss->stream_mutex);
        return -RIG_EINVAL;
    }

    *slot = NULL;
    stream->active = 0;
    pthread_mutex_unlock(&ss->stream_mutex);

    return stream_teardown(ss, stream);
}


/* ------------------------------------------------------------------ */
/* rig_stream_read                                                     */
/* ------------------------------------------------------------------ */

/* The byte that means silence in a sample format: the midpoint of the range,
 * which is 0 for signed and float formats but 0x80 for unsigned bytes. */
static unsigned char stream_silence_byte(rig_stream_format_t format)
{
    return (format == RIG_STREAM_FORMAT_PCM_U8
            || format == RIG_STREAM_FORMAT_IQ_CU8) ? 0x80 : 0x00;
}

/* The one mapping from ring state to a read's terminal result, used before
 * and after the wait so the two can never disagree. A deliberate close wins:
 * it is the application's own action and must not turn into an I/O error
 * report. A failed ring keeps handing out what it holds and reports -RIG_EIO
 * only once empty. RIG_OK means neither applies. Caller holds rb->lock. */
static int stream_read_terminal_locked(const struct rig_stream_ringbuf *rb)
{
    if (rb->closing)
    {
        return -RIG_ENAVAIL;
    }

    if (rb->failed && rb->count == 0)
    {
        return -RIG_EIO;
    }

    return RIG_OK;
}

int HAMLIB_API rig_stream_read(RIG *rig,
                               rig_stream_t *stream,
                               void *buffer,
                               size_t buffer_size,
                               size_t *bytes_read,
                               int timeout_ms,
                               struct rig_stream_read_info *info)
{
    rig_debug(RIG_DEBUG_TRACE, "%s called\n", __func__);

    if (!rig || !stream || !buffer || !bytes_read)
    {
        return -RIG_EINVAL;
    }

    if (info)
    {
        memset(info, 0, sizeof(*info));
    }

    *bytes_read = 0;

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    if (!stream_type_is_rx(stream->type))
    {
        stream_guard_leave(rig, stream);
        return -RIG_EINVAL;
    }

    struct rig_stream_ringbuf *rb = &stream->ringbuf;

    uint64_t first_index;
    int ret;

    /* Use backend hook if available */
    if (STREAM_OP(rig, stream_read))
    {
        /* Paused: don't deliver data, leave stream intact */
        if (stream->paused)
        {
            *bytes_read = 0;
            ret = -RIG_ETIMEOUT;
            goto out;
        }

        ret = STREAM_OP(rig, stream_read)(rig, stream, buffer, buffer_size,
                                          bytes_read, timeout_ms, info);

        /* Muted: consume as usual but hand back silence. */
        if (ret == RIG_OK && stream->muted && *bytes_read > 0)
        {
            memset(buffer, stream_silence_byte(stream->config.format),
                   *bytes_read);
        }

        goto out;
    }

    pthread_mutex_lock(&rb->lock);

    ret = stream_read_terminal_locked(rb);

    if (ret != RIG_OK)
    {
        pthread_mutex_unlock(&rb->lock);
        *bytes_read = 0;
        goto out;
    }

    /* Paused: don't deliver data, leave ring buffer intact */
    if (stream->paused)
    {
        pthread_mutex_unlock(&rb->lock);
        *bytes_read = 0;
        ret = -RIG_ETIMEOUT;
        goto out;
    }

    stream->blocked_waiters++;

    if (stream_ringbuf_wait_data_locked(rb, timeout_ms) < 0 || stream->paused)
    {
        ret = stream_read_terminal_locked(rb);

        if (ret == RIG_OK)
        {
            ret = -RIG_ETIMEOUT;
        }

        if (--stream->blocked_waiters == 0 && rb->closing)
        {
            pthread_cond_signal(&stream->quiesced);
        }

        pthread_mutex_unlock(&rb->lock);
        *bytes_read = 0;
        goto out;
    }

    if (stream->is_codec)
    {
        /* Codec stream: exactly ONE whole codec frame per call. The
         * record's start index and duration drive the accounting; a
         * buffer of rig_stream_get_max_payload() bytes always
         * suffices. */
        size_t flen = 0;
        uint32_t fdur = 0;
        uint64_t fidx = 0;
        int cret = codec_consume_locked(stream, buffer, buffer_size,
                                        &flen, &fdur, &fidx);

        if (cret != RIG_OK)
        {
            if (--stream->blocked_waiters == 0 && rb->closing)
            {
                pthread_cond_signal(&stream->quiesced);
            }

            pthread_mutex_unlock(&rb->lock);
            *bytes_read = 0;
            ret = cret;
            goto out;
        }

        stream_consume_account_locked(stream, fidx, fdur, info);
        pthread_mutex_unlock(&rb->lock);

        /* Muted: the frame is consumed and DISCARDED — zeroed bytes are
         * not a valid codec frame, so the app gets no data instead. */
        if (stream->muted)
        {
            *bytes_read = 0;
        }
        else
        {
            *bytes_read = flen;
        }

        if (info)
        {
            info->codec_frame_samples = fdur;
            stream_fill_read_time(stream, info);
        }

        pthread_mutex_lock(&rb->lock);

        if (--stream->blocked_waiters == 0 && rb->closing)
        {
            pthread_cond_signal(&stream->quiesced);
        }

        pthread_mutex_unlock(&rb->lock);

        ret = RIG_OK;
        goto out;
    }

    first_index = stream_first_readable_index_locked(stream);
    *bytes_read = stream_ringbuf_consume_locked(rb, buffer, buffer_size);

    /* Account for the consume in the same critical section as the consume
     * itself, so a concurrent stream_skip_samples() cannot land between them
     * and mis-attribute the gap (gap vs overrun). */
    {
        uint64_t frames = stream->frame_bytes > 0
                          ? *bytes_read / (uint64_t)stream->frame_bytes : 0;
        stream_consume_account_locked(stream, first_index, frames, info);
    }

    pthread_mutex_unlock(&rb->lock);

    /* Muted: consume data from ring buffer but return silence */
    if (stream->muted)
    {
        memset(buffer, stream_silence_byte(stream->config.format), *bytes_read);
    }

    if (info)
    {
        stream_fill_read_time(stream, info);
    }

    pthread_mutex_lock(&rb->lock);

    if (--stream->blocked_waiters == 0 && rb->closing)
    {
        pthread_cond_signal(&stream->quiesced);
    }

    pthread_mutex_unlock(&rb->lock);

    ret = RIG_OK;

out:
    stream_guard_leave(rig, stream);
    return ret;
}


/* ------------------------------------------------------------------ */
/* rig_stream_write                                                    */
/* ------------------------------------------------------------------ */

/* Producer sample index; caller must hold stream->ringbuf.lock. */
static uint64_t stream_samples_written_locked(const struct rig_stream *stream)
{
    if (stream->is_codec)
    {
        return stream->codec_pos;
    }

    return (stream->frame_bytes > 0
            ? stream->ringbuf.write_total / (uint64_t)stream->frame_bytes
            : 0)
           + stream->skipped_samples;
}


/* EOB binds after the last accepted sample, separately from the start. */
static int stream_prepare_tx_target(rig_stream_t *stream,
                                    const struct rig_stream_write_info *info,
                                    struct rig_stream_tx_target *target)
{
    if (info->time_valid)
    {
        if (!(stream->caps_flags & (RIG_STREAM_CAP_TIMED_TX_COARSE
                                    | RIG_STREAM_CAP_TIMED_TX_SAMPLE)))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: backend does not support timed TX\n", __func__);
            return -RIG_ENAVAIL;
        }

        if (stream->tx_horizon_ms > 0)
        {
            int64_t now_s;
            uint64_t now_ps;
            stream_time_now(&now_s, &now_ps);

            int64_t lead_ms = stream_time_diff_ms(info->seconds,
                                                  info->picoseconds,
                                                  now_s, now_ps);

            if (lead_ms > stream->tx_horizon_ms)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: target %lld ms ahead exceeds horizon %d ms\n",
                          __func__, (long long)lead_ms,
                          stream->tx_horizon_ms);
                return -RIG_EINVAL;
            }
        }
    }

    memset(target, 0, sizeof(*target));
    target->flags = info->flags & RIG_STREAM_TIME_FLAG_SOB;

    if (info->time_valid)
    {
        target->flags |= RIG_STREAM_TIME_FLAG_TX_TIMED;
        target->seconds = info->seconds;
        target->picoseconds = info->picoseconds;
    }

    return RIG_OK;
}


/* Remaining time on the original call budget, including converter contention. */
static int stream_remaining_ms(const struct timespec *start, int timeout_ms)
{
    if (timeout_ms <= 0)
    {
        return timeout_ms;
    }

    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t elapsed = ((int64_t)(now.tv_sec - start->tv_sec) * 1000000000LL
                       + now.tv_nsec - start->tv_nsec) / 1000000LL;
    return elapsed < timeout_ms ? timeout_ms - (int)elapsed : 0;
}

static int stream_stop_status_locked(const struct rig_stream_ringbuf *rb)
{
    return rb->closing ? -RIG_ENAVAIL : rb->failed ? -RIG_EIO : RIG_OK;
}

static void stream_mark_failed_locked(struct rig_stream *stream,
                                      unsigned int reason)
{
    if (!stream->ringbuf.failed)
    {
        stream->ringbuf.failed = 1;
        stream->fail_reason = reason;
        stream_cancel_locked(stream);
    }

    pthread_cond_broadcast(&stream->ringbuf.data_available);
    pthread_cond_broadcast(&stream->write_event_available);
}

static size_t discard_tx_tail(void *ctx, const void *buf, size_t len)
{
    (void)ctx;
    (void)buf;
    return len;
}

/* Consumer reads can deliver retained output between application calls.
 * Only a sealed resampling segment can release audio still in the filter. */
static void stream_refill_conversion(void *ctx, int discard)
{
    struct rig_stream *stream = ctx;
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    discard = discard || stream_stop_status_locked(rb) != RIG_OK;
    stream_conv_sink_fn sink = discard ? discard_tx_tail : conv_tx_ring_sink_locked;
    int finish_rate = stream->conv_sealed
                      && (stream->conversions & RIG_STREAM_CONV_RATE);

    if (!finish_rate && discard)
    {
        /* Published targets already include these retained frames. */
        stream->skipped_samples += stream_conv_pending_frames(stream->conv);
    }

    int pending = finish_rate ? stream_conv_finish(stream->conv, sink, stream)
                  : stream_conv_flush_pending(stream->conv, sink, stream);

    if (pending > 0)
    {
        return;
    }

    if (pending < 0)
    {
        stream_mark_failed_locked(stream, RIG_COMM_REASON_NONE);
    }

    uint64_t end = stream_samples_written_locked(stream);

    for (int i = 1; i <= stream->unbound_tx_targets; i++)
    {
        int idx = (stream->tx_target_head + RIG_STREAM_TX_TARGET_DEPTH - i)
                  % RIG_STREAM_TX_TARGET_DEPTH;
        stream->tx_targets[idx].sample_index = end;
    }

    rb->refill = NULL;
    rb->refill_ctx = NULL;
    stream->conv_sealed = 0;
    stream->unbound_tx_targets = 0;
    pthread_cond_broadcast(&rb->data_available);
}

static void stream_arm_refill_locked(rig_stream_t *stream, int sealed)
{
    stream->conv_sealed = sealed;
    stream->ringbuf.refill = stream_refill_conversion;
    stream->ringbuf.refill_ctx = stream;
}

/* A resampled EOB remains unbound until all filter output has been queued. */
static void stream_bind_eob_target_locked(rig_stream_t *stream)
{
    size_t retained = stream_conv_pending_frames(stream->conv);
    struct rig_stream_tx_target target =
    {
        .flags = RIG_STREAM_TIME_FLAG_EOB,
        .sample_index = stream_samples_written_locked(stream) + retained,
    };

    stream->tx_burst_open = 0;
    stream->tx_eob_pending = 0;

    if (retained || (stream->conv && (stream->conversions & RIG_STREAM_CONV_RATE)))
    {
        stream_arm_refill_locked(stream, 1);
    }

    stream_push_tx_target_locked(stream, &target);

    if (stream->ringbuf.refill)
    {
        stream_refill_conversion(stream, 0);
    }
}

static int stream_write_pcm(struct rig_stream *stream, const void *buffer,
                            size_t buffer_size, size_t frame_bytes,
                            size_t *bytes_written, const struct timespec *start,
                            int timeout_ms, struct rig_stream_tx_target *target,
                            int have_target, int end_burst)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;

    if (buffer_size == 0)
    {
        pthread_mutex_lock(&rb->lock);
        int ret = stream_stop_status_locked(rb);

        if (ret == RIG_OK)
        {
            if (have_target)
            {
                target->sample_index = stream_samples_written_locked(stream)
                                       + stream_conv_pending_frames(stream->conv);
                stream_push_tx_target_locked(stream, target);
                stream->tx_burst_open = 1;
            }

            if (end_burst)
            {
                stream_bind_eob_target_locked(stream);
                ret = stream_stop_status_locked(rb);
            }
        }

        pthread_mutex_unlock(&rb->lock);
        return ret;
    }

    for (;;)
    {
        const unsigned char *next = (const unsigned char *)buffer
                                    + *bytes_written;
        size_t remaining = buffer_size - *bytes_written;

        if (stream->conv && remaining / frame_bytes > STREAM_CONV_CHUNK_FRAMES)
        {
            remaining = STREAM_CONV_CHUNK_FRAMES * frame_bytes;
        }

        pthread_mutex_lock(&rb->lock);
        int ret = stream_stop_status_locked(rb);

        if (ret != RIG_OK)
        {
            pthread_mutex_unlock(&rb->lock);
            return ret;
        }

        uint64_t position = have_target
                            ? stream_samples_written_locked(stream)
                            + stream_conv_pending_frames(stream->conv)
                            : 0;
        ssize_t consumed = stream->conv
                           ? stream_conv_process_bounded(stream->conv, next,
                               remaining,
                               conv_tx_ring_sink_locked,
                               stream)
                           : (ssize_t)stream_ringbuf_write_bounded_locked(
                               rb, next, remaining, frame_bytes);

        if (consumed < 0)
        {
            pthread_mutex_unlock(&rb->lock);
            return -RIG_EINVAL;
        }

        if (consumed > 0)
        {
            if (have_target)
            {
                target->sample_index = position;
                stream_push_tx_target_locked(stream, target);
                stream->tx_burst_open = 1;
                have_target = 0;
            }

            *bytes_written += (size_t)consumed;

            if (end_burst && *bytes_written == buffer_size)
            {
                stream_bind_eob_target_locked(stream);
            }
            else if (end_burst)
            {
                stream->tx_burst_open = 1;
                stream->tx_eob_pending = 1;
            }
        }

        if (stream->conv && !stream->conv_sealed)
        {
            if (stream_conv_pending_frames(stream->conv))
            {
                stream_arm_refill_locked(stream, 0);
            }
            else if (rb->refill)
            {
                stream_refill_conversion(stream, 0);
            }
        }

        ret = stream_stop_status_locked(rb);
        pthread_mutex_unlock(&rb->lock);

        if (ret != RIG_OK || *bytes_written == buffer_size)
        {
            return ret;
        }

        if ((consumed == 0 || (size_t)consumed < remaining)
                && stream_remaining_ms(start, timeout_ms) == 0)
        {
            return *bytes_written ? RIG_OK : -RIG_ETIMEOUT;
        }

        if (consumed == 0)
        {
            usleep(1000);
        }
    }
}

enum stream_pcm_operation
{
    STREAM_PCM_WRITE, STREAM_PCM_MARKER, STREAM_PCM_END
};

enum stream_pcm_owner
{
    STREAM_PCM_NONE, STREAM_PCM_ACTIVE, STREAM_PCM_MUTED_END
};

/* A concurrent drain joins the current segment even if the caller is
 * descheduled until another write has already started the next one. */
static int stream_begin_pcm(struct rig_stream *stream,
                            enum stream_pcm_operation operation, int end_burst,
                            const struct timespec *start, int timeout_ms,
                            enum stream_pcm_owner *owner)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    int ret;
    int waited = 0;
    int muted = 0;

    pthread_mutex_lock(&rb->lock);
    uint64_t segment = stream->drained_segments;

    for (;;)
    {
        ret = stream_stop_status_locked(rb);

        if (ret != RIG_OK
                || (operation == STREAM_PCM_END
                    && segment != stream->drained_segments))
        {
            break;
        }

        /* Unmuting while a closing marker waits must not restore its audio. */
        if (operation != STREAM_PCM_END && stream->muted)
        {
            muted = 1;
        }

        /* Only a muted end of an existing burst needs a producer slot. */
        if (muted && (!end_burst || !stream->tx_burst_open))
        {
            break;
        }

        if (operation == STREAM_PCM_END)
        {
            if (stream->conv && (stream->conversions & RIG_STREAM_CONV_RATE))
            {
                stream->tx_draining = 1;
            }
        }
        else if (stream->tx_draining && !muted)
        {
            ret = -RIG_EINVAL;
            break;
        }

        if (!stream->pcm_busy
                && (!stream->conv_sealed || muted
                    || operation == STREAM_PCM_MARKER))
        {
            stream->pcm_busy = 1;
            *owner = muted ? STREAM_PCM_MUTED_END : STREAM_PCM_ACTIVE;
            break;
        }

        if (stream_remaining_ms(start, timeout_ms) == 0)
        {
            ret = -RIG_ETIMEOUT;
            break;
        }

        pthread_mutex_unlock(&rb->lock);

        if (!waited)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: waiting for PCM admission\n",
                      __func__);
            waited = 1;
        }

        usleep(1000);
        pthread_mutex_lock(&rb->lock);
    }

    pthread_mutex_unlock(&rb->lock);
    return ret;
}

static void stream_end_pcm(struct rig_stream *stream, int finished)
{
    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->pcm_busy = 0;

    if (finished)
    {
        stream->tx_draining = 0;
        stream->drained_segments++;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);
}

int HAMLIB_API rig_stream_write(RIG *rig,
                                rig_stream_t *stream,
                                const void *buffer,
                                size_t buffer_size,
                                size_t *bytes_written,
                                int timeout_ms,
                                const struct rig_stream_write_info *info)
{
    rig_debug(RIG_DEBUG_TRACE, "%s called\n", __func__);

    if (!rig || !stream || !buffer || !bytes_written)
    {
        return -RIG_EINVAL;
    }

    *bytes_written = 0;

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    if (!stream_type_is_tx(stream->type))
    {
        stream_guard_leave(rig, stream);
        return -RIG_EINVAL;
    }

    if (info && ((info->flags & ~(RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB))
                 || (info->time_valid && info->picoseconds >= RIG_STREAM_PS_PER_SEC)))
    {
        stream_guard_leave(rig, stream);
        return -RIG_EINVAL;
    }

    int ret = RIG_OK;
    enum stream_pcm_owner owner = STREAM_PCM_NONE;
    int bind_eob = info && (info->flags & RIG_STREAM_TIME_FLAG_EOB);
    const struct rig_stream_write_info end = { .flags = RIG_STREAM_TIME_FLAG_EOB };
    size_t offered = buffer_size;
    size_t frame_bytes = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    /* The source is gone: nothing written now can ever reach the radio, and
     * accepting it would only fill the ring and report overruns for a dead
     * stream. */
    if (stream_is_failed(stream))
    {
        *bytes_written = 0;
        ret = -RIG_EIO;
        goto out;
    }

    if (!stream->is_codec)
    {
        frame_bytes = (size_t)rig_stream_format_sample_size(stream->config.format)
                      * stream->config.channels;

        if (!frame_bytes || buffer_size % frame_bytes)
        {
            ret = -RIG_EINVAL;
            goto out;
        }

        ret = stream_begin_pcm(stream, buffer_size ? STREAM_PCM_WRITE
                               : STREAM_PCM_MARKER, bind_eob,
                               &start, timeout_ms, &owner);

        if (ret != RIG_OK)
        {
            goto out;
        }
    }

    if (stream->is_codec ? stream->muted : owner == STREAM_PCM_NONE)
    {
        *bytes_written = buffer_size;
        goto out;
    }

    /* End the audible prefix through the normal marker path. */
    if (owner == STREAM_PCM_MUTED_END)
    {
        buffer_size = 0;
        info = &end;
    }

    struct rig_stream_tx_target target;

    int have_target = 0;

    if (info && (info->time_valid || info->flags))
    {
        ret = stream_prepare_tx_target(stream, info, &target);

        if (ret != RIG_OK)
        {
            goto out;
        }

        have_target = target.flags != 0;
    }

    if (stream->tx_write_prepare)
    {
        ret = stream->tx_write_prepare(stream,
                                       stream_remaining_ms(&start, timeout_ms),
                                       info);

        if (ret != RIG_OK)
        {
            goto out;
        }
    }

    if (STREAM_OP(rig, stream_write))
    {
        ret = STREAM_OP(rig, stream_write)(rig, stream, buffer, buffer_size,
                                           bytes_written, timeout_ms, info);

        if (owner && info && (*bytes_written || (!buffer_size && ret == RIG_OK)))
        {
            pthread_mutex_lock(&stream->ringbuf.lock);

            if (bind_eob)
            {
                stream->tx_burst_open = *bytes_written < buffer_size;
            }
            else if (have_target)
            {
                stream->tx_burst_open = 1;
            }

            pthread_mutex_unlock(&stream->ringbuf.lock);
        }

        goto out;
    }

    if (stream->is_codec)
    {
        if (buffer_size == 0 && (have_target || bind_eob)
                && info->codec_frame_samples == 0)
        {
            pthread_mutex_lock(&stream->ringbuf.lock);
            ret = stream_stop_status_locked(&stream->ringbuf);

            if (ret == RIG_OK && have_target)
            {
                target.sample_index = stream->codec_pos;
                stream_push_tx_target_locked(stream, &target);
                pthread_cond_broadcast(&stream->ringbuf.data_available);
            }

            if (ret == RIG_OK && bind_eob)
            {
                stream_bind_eob_target_locked(stream);
            }

            pthread_mutex_unlock(&stream->ringbuf.lock);
            goto out;
        }

        /* Codec stream: exactly ONE whole codec frame per call, duration
         * declared via write_info. Never dropped and never overwritten:
         * on a full ring the call polls for space up to timeout_ms. */
        uint32_t dur = info ? info->codec_frame_samples : 0;

        for (;;)
        {
            ssize_t got = codec_produce(stream, buffer, buffer_size, dur,
                                        0, 0, 0,
                                        have_target ? &target : NULL);

            if (got < 0)
            {
                *bytes_written = 0;
                ret = (int)got;
                goto out;
            }

            if (got > 0)
            {
                *bytes_written = (size_t)got;

                if (bind_eob)
                {
                    pthread_mutex_lock(&stream->ringbuf.lock);
                    stream_bind_eob_target_locked(stream);
                    ret = stream_stop_status_locked(&stream->ringbuf);
                    pthread_mutex_unlock(&stream->ringbuf.lock);
                }

                goto out;
            }

            if (stream_remaining_ms(&start, timeout_ms) == 0)
            {
                *bytes_written = 0;
                ret = -RIG_ETIMEOUT;
                goto out;
            }

            /* The consumer died while we waited for space: it never will. */
            if (stream_is_failed(stream))
            {
                *bytes_written = 0;
                ret = -RIG_EIO;
                goto out;
            }

            usleep(1000);
        }
    }

    ret = stream_write_pcm(stream, buffer, buffer_size, frame_bytes,
                           bytes_written, &start, timeout_ms, &target,
                           have_target, bind_eob);

out:

    if (owner)
    {
        if (owner == STREAM_PCM_MUTED_END && ret == RIG_OK)
        {
            *bytes_written = offered;
        }

        stream_end_pcm(stream, 0);
    }

    stream_guard_leave(rig, stream);
    return ret;
}


static struct timespec stream_wait_deadline(struct rig_stream *stream,
        int timeout_ms)
{
    struct timespec ts;
    clockid_t clk = stream->ringbuf.use_monotonic
                    ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    clock_gettime(clk, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (timeout_ms % 1000) * 1000000L;

    if (ts.tv_nsec >= 1000000000L)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    return ts;
}


enum stream_tx_wait_result stream_tx_wait_locked(struct rig_stream *stream,
        size_t min_bytes, int check_targets, int timeout_ms)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    struct timespec deadline;
    int have_deadline = 0;
    int expired = 0;

    for (;;)
    {
        if (rb->closing || rb->failed) { return STREAM_TX_STOPPED; }

        if (stream->paused) { return STREAM_TX_PAUSED; }

        if (check_targets && stream_has_tx_target_locked(stream))
        {
            return STREAM_TX_TARGET;
        }

        if (rb->count >= min_bytes) { return STREAM_TX_DATA; }

        if (expired || timeout_ms == 0)
        {
            if (expired && !rb->count && rb->write_total)
            {
                rb->underrun_count++;
            }

            return STREAM_TX_TIMEOUT;
        }

        if (timeout_ms < 0)
        {
            pthread_cond_wait(&rb->data_available, &rb->lock);
        }
        else
        {
            if (!have_deadline)
            {
                deadline = stream_wait_deadline(stream, timeout_ms);
                have_deadline = 1;
            }

            expired = pthread_cond_timedwait(&rb->data_available, &rb->lock,
                                             &deadline) == ETIMEDOUT;
        }
    }
}


/* ------------------------------------------------------------------ */
/* rig_stream_drain                                                    */
/* ------------------------------------------------------------------ */

int stream_drain_ring(struct rig_stream *stream, int timeout_ms,
                      const int *dispatch_status)
{
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;)
    {
        pthread_mutex_lock(&rb->lock);
        int ret = stream_stop_status_locked(rb);

        if (ret == RIG_OK && dispatch_status)
        {
            ret = *dispatch_status;
        }

        if (ret == RIG_OK && (rb->count > 0 || rb->refill != NULL))
        {
            ret = -RIG_ETIMEOUT;
        }

        pthread_mutex_unlock(&rb->lock);

        if (ret != -RIG_ETIMEOUT || stream_remaining_ms(&start, timeout_ms) == 0)
        {
            return ret;
        }

        usleep(1000);
    }
}

static int stream_drain(RIG *rig, rig_stream_t *stream, int timeout_ms,
                        int finish)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream || stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    enum stream_pcm_owner owner = STREAM_PCM_NONE;
    int ret;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    if (stream_type_is_tx(stream->type) && !stream->is_codec
            && !STREAM_OP(rig, stream_write))
    {
        if (finish)
        {
            ret = stream_begin_pcm(stream, STREAM_PCM_END, 0, &start,
                                   timeout_ms, &owner);

            if (!owner)
            {
                goto out;
            }
        }

        struct rig_stream_ringbuf *rb = &stream->ringbuf;

        pthread_mutex_lock(&rb->lock);
        ret = stream_stop_status_locked(rb);

        if (ret == RIG_OK)
        {
            if (finish && stream->tx_eob_pending)
            {
                stream_bind_eob_target_locked(stream);
            }
            else if (finish && stream->conv
                     && (stream->conversions & RIG_STREAM_CONV_RATE))
            {
                stream_arm_refill_locked(stream, 1);
                stream_refill_conversion(stream, 0);
            }
        }

        for (;;)
        {
            ret = stream_stop_status_locked(rb);

            if (ret != RIG_OK || !rb->refill)
            {
                pthread_mutex_unlock(&rb->lock);
                break;
            }

            pthread_mutex_unlock(&rb->lock);

            if (stream_remaining_ms(&start, timeout_ms) == 0)
            {
                ret = -RIG_ETIMEOUT;
                break;
            }

            usleep(1000);
            pthread_mutex_lock(&rb->lock);
        }

        if (ret != RIG_OK)
        {
            goto out;
        }
    }

    int (*drain)(RIG *, struct rig_stream *, int) =
        !finish && stream->tx_drain_passive ? stream->tx_drain_passive
        : STREAM_OP(rig, stream_drain);

    if (drain)
    {
        for (;;)
        {
            /* A passive drain leaves an open segment alone, but an EOB
             * already accepted over UDP still owns its retained tail. */
            struct rig_stream_ringbuf *rb = &stream->ringbuf;
            pthread_mutex_lock(&rb->lock);
            ret = stream_stop_status_locked(rb);
            int refilling = rb->refill != NULL;
            pthread_mutex_unlock(&rb->lock);

            if (ret != RIG_OK)
            {
                break;
            }

            int remaining = stream_remaining_ms(&start, timeout_ms);

            if (refilling)
            {
                if (remaining == 0)
                {
                    ret = -RIG_ETIMEOUT;
                    break;
                }

                usleep(1000);
                continue;
            }

            /* Older backend hooks accept finite millisecond budgets. */
            int retry = owner && remaining < 0;
            ret = drain(rig, stream, retry ? 100 : remaining);

            if (!retry || ret != -RIG_ETIMEOUT)
            {
                break;
            }

            usleep(1000);
        }
    }
    else
    {
        int remaining = stream_remaining_ms(&start, timeout_ms);
        ret = stream_drain_ring(stream, remaining, NULL);
    }

out:

    if (owner)
    {
        stream_end_pcm(stream, ret == RIG_OK);
    }

    stream_guard_leave(rig, stream);
    return ret;
}

int HAMLIB_API rig_stream_drain(RIG *rig, rig_stream_t *stream, int timeout_ms)
{
    return stream_drain(rig, stream, timeout_ms, 1);
}

int stream_drain_passive(RIG *rig, rig_stream_t *stream, int timeout_ms)
{
    return stream_drain(rig, stream, timeout_ms, 0);
}


/* ------------------------------------------------------------------ */
/* rig_stream_get_hardware_time                                        */
/* ------------------------------------------------------------------ */

int HAMLIB_API rig_stream_get_hardware_time(RIG *rig, rig_stream_t *stream,
        struct rig_stream_time_anchor *now)
{
    if (!rig || !stream || !now)
    {
        return -RIG_EINVAL;
    }

    /* Zero first so the reserved tail is cleared whether the backend or the
     * host fallback fills the anchor. */
    memset(now, 0, sizeof(*now));

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    int ret;

    if (STREAM_OP(rig, stream_hardware_time))
    {
        ret = STREAM_OP(rig, stream_hardware_time)(rig, stream, now);
        goto out;
    }

    /* Host fallback: CLOCK_REALTIME, not tied to the radio sample clock */
    now->sample_index = rig_stream_get_samples_written(stream);
    stream_time_now(&now->seconds, &now->picoseconds);
    now->source = RIG_STREAM_TIME_SRC_HOST;
    now->accuracy = RIG_STREAM_TIME_ACC_MS;
    ret = RIG_OK;

out:
    stream_guard_leave(rig, stream);
    return ret;
}


/* ------------------------------------------------------------------ */
/* Loss accounting: producer index, gap marking, cause attribution     */
/* ------------------------------------------------------------------ */

/* Caller must hold stream->ringbuf.lock. */
uint64_t stream_first_readable_index_locked(struct rig_stream *stream)
{
    if (stream->frame_bytes <= 0)
    {
        return 0;
    }

    uint64_t consumed_bytes = stream->ringbuf.write_total
                              - stream->ringbuf.count;
    return consumed_bytes / (uint64_t)stream->frame_bytes
           + stream->skipped_samples;
}


void stream_skip_samples(struct rig_stream *stream, uint64_t dropped_samples,
                         uint8_t drop_flag)
{
    /* Backends report losses in their own (native) sample domain; the ring
     * accounting runs in the consumer domain, so scale under RX rate
     * conversion (identity otherwise). */
    dropped_samples = stream_scale_backend_samples(stream, dropped_samples);

    pthread_mutex_lock(&stream->ringbuf.lock);

    /* The local-overrun marker is internal: the reader sees a plain OVERRUN. */
    stream->pending_drop_flags |= (drop_flag == STREAM_DROP_LOCAL_OVERRUN)
                                  ? RIG_STREAM_DROP_OVERRUN : drop_flag;

    switch (drop_flag)
    {
    case STREAM_DROP_LOCAL_OVERRUN:
        stream->backend_overruns++;

        if (dropped_samples == 0)
        {
            stream->pending_drop_flags |= RIG_STREAM_DROP_UNSIZED;
        }

        stream->dropped_samples_overrun += dropped_samples;
        break;

    case RIG_STREAM_DROP_GAP:
        stream->gap_count++;

        /* A codec stream's producer index accumulates in codec_pos; a
         * radio-side gap advances it so the next frame's start index
         * exposes the hole. */
        if (stream->is_codec)
        {
            stream->codec_pos += dropped_samples;
        }


        if (dropped_samples == 0)
        {
            stream->gaps_unknown++;
            stream->pending_drop_flags |= RIG_STREAM_DROP_UNSIZED;
        }
        else
        {
            stream->dropped_samples_gap += dropped_samples;
        }

        break;

    case RIG_STREAM_DROP_OVERRUN:
        stream->remote_overruns++;
        stream->dropped_samples_overrun += dropped_samples;
        break;

    case RIG_STREAM_DROP_LINK:
        stream->link_loss++;
        stream->dropped_samples_link += dropped_samples;
        break;

    default:
        break;
    }

    if (dropped_samples > 0)
    {
        stream->skipped_samples += dropped_samples;
        stream->skip_samples_unread += dropped_samples;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);
}



int stream_fill_gap(struct rig_stream *stream, uint64_t native_samples,
                    uint8_t cause)
{
    unsigned char silence[4096];
    uint64_t fill_samples, rest_samples, remaining;
    int bpf;

    if (!stream || stream->is_codec
            || (cause != RIG_STREAM_DROP_GAP && cause != RIG_STREAM_DROP_OVERRUN))
    {
        return -RIG_EINVAL;
    }

    uint8_t skip_flag = (cause == RIG_STREAM_DROP_GAP)
                        ? RIG_STREAM_DROP_GAP : STREAM_DROP_LOCAL_OVERRUN;

    int is_codec;
    int geometry_ret = stream_frame_geometry(stream->backend_config.format,
        stream->backend_config.channels, &bpf, &is_codec);

    /* Nothing to size the fill by: report the loss without inventing
     * anything. */
    if (native_samples == 0 || geometry_ret != RIG_OK || bpf <= 0)
    {
        stream_skip_samples(stream, native_samples, skip_flag);
        return RIG_OK;
    }

    /* Conceal at most one second; a longer outage is a hole, not a pause. */
    fill_samples = native_samples;

    if (stream->backend_config.sample_rate > 0
            && fill_samples > (uint64_t)stream->backend_config.sample_rate)
    {
        fill_samples = (uint64_t)stream->backend_config.sample_rate;
    }

    rest_samples = native_samples - fill_samples;

    /* Flags and counters first, so the read that consumes the silence
     * already carries them. */
    pthread_mutex_lock(&stream->ringbuf.lock);

    uint64_t concealed = stream_scale_backend_samples(stream, fill_samples);

    stream->pending_drop_flags |= cause | RIG_STREAM_DROP_CONCEALED;

    if (cause == RIG_STREAM_DROP_GAP)
    {
        stream->gap_count++;
        stream->concealed_samples_gap += concealed;
    }
    else
    {
        stream->backend_overruns++;
        stream->concealed_samples_overrun += concealed;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);

    memset(silence, stream_silence_byte(stream->backend_config.format),
           sizeof(silence));
    remaining = fill_samples * (uint64_t)bpf;

    while (remaining > 0)
    {
        size_t chunk = sizeof(silence) - (sizeof(silence) % (size_t)bpf);

        if ((uint64_t)chunk > remaining)
        {
            chunk = (size_t)remaining;
        }

        (void)stream_backend_write(stream, silence, chunk);
        remaining -= chunk;
    }

    /* The part beyond the cap is reported as an index hole. It adds to the
     * same event, so it must not count a second one. */
    if (rest_samples > 0)
    {
        uint64_t hole = stream_scale_backend_samples(stream, rest_samples);

        pthread_mutex_lock(&stream->ringbuf.lock);

        if (cause == RIG_STREAM_DROP_GAP)
        {
            stream->dropped_samples_gap += hole;
        }
        else
        {
            stream->dropped_samples_overrun += hole;
        }

        stream->skipped_samples += hole;
        stream->skip_samples_unread += hole;
        pthread_mutex_unlock(&stream->ringbuf.lock);
    }

    return RIG_OK;
}


void stream_mark_failed(struct rig_stream *stream, unsigned int reason)
{
    if (!stream)
    {
        return;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);
    stream_mark_failed_locked(stream, reason);
    pthread_mutex_unlock(&stream->ringbuf.lock);
}


int stream_is_failed(struct rig_stream *stream)
{
    int failed;

    pthread_mutex_lock(&stream->ringbuf.lock);
    failed = stream->ringbuf.failed;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    return failed;
}


int HAMLIB_API rig_stream_get_stats(RIG *rig, rig_stream_t *stream,
                                    struct rig_stream_stats *stats)
{
    if (!rig || !stream || !stats)
    {
        return -RIG_EINVAL;
    }

    /* Zero the reserved tail (and any field not set below). */
    memset(stats, 0, sizeof(*stats));

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);

    /* overruns/underruns are LOCAL-ring only; remote losses are separate. */
    stats->overruns = (uint32_t)stream->ringbuf.overrun_count
                      + stream->backend_overruns;
    stats->underruns = (uint32_t)stream->ringbuf.underrun_count;
    stats->gaps = (uint32_t)stream->gap_count;
    stats->gaps_unknown = stream->gaps_unknown;
    stats->link_loss = stream->link_loss;
    stats->tx_late = stream->tx_late;
    stats->remote_overruns = stream->remote_overruns;
    stats->remote_underruns = stream->remote_underruns;
    stats->write_events_dropped = stream->write_events_dropped;
    stats->dropped_samples_gap = stream->dropped_samples_gap;
    stats->dropped_samples_overrun = stream->dropped_samples_overrun;
    stats->dropped_samples_link = stream->dropped_samples_link;
    stats->codec_frames = stream->codec_frames;
    stats->concealed_samples_gap = stream->concealed_samples_gap;
    stats->concealed_samples_overrun = stream->concealed_samples_overrun;
    stats->fail_reason = stream->fail_reason;

    pthread_mutex_unlock(&stream->ringbuf.lock);

    stream_guard_leave(rig, stream);
    return RIG_OK;
}


void stream_write_event_init(struct rig_stream *stream)
{
    /* Match the ringbuf condvar clock so the timed wait uses one time base. */
#if defined(_POSIX_CLOCK_SELECTION) && _POSIX_CLOCK_SELECTION >= 0

    if (stream->ringbuf.use_monotonic)
    {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);

        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0)
        {
            pthread_cond_init(&stream->write_event_available, &attr);
            pthread_cond_init(&stream->quiesced, &attr);
            pthread_condattr_destroy(&attr);
            return;
        }

        pthread_condattr_destroy(&attr);
    }

#endif
    pthread_cond_init(&stream->write_event_available, NULL);
    pthread_cond_init(&stream->quiesced, NULL);
}


void stream_write_event_destroy(struct rig_stream *stream)
{
    pthread_cond_destroy(&stream->write_event_available);
    pthread_cond_destroy(&stream->quiesced);
}


void stream_record_write_status(struct rig_stream *stream,
                                const struct rig_stream_write_status *ev,
                                int remote)
{
    if (!stream || !ev)
    {
        return;
    }

    /* Stored copy carries an authoritative REMOTE flag from the caller. */
    struct rig_stream_write_status e = *ev;

    if (remote)
    {
        e.flags |= RIG_STREAM_WRITE_STATUS_REMOTE;
    }
    else
    {
        e.flags &= ~RIG_STREAM_WRITE_STATUS_REMOTE;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);

    /* Bump the matching aggregate counter. Local ring over/underruns are
     * already counted by the ring itself; only LATE and remote-reported
     * losses are tallied here. */
    switch (e.event)
    {
    case RIG_STREAM_WRITE_EVENT_LATE:
        stream->tx_late++;
        break;

    case RIG_STREAM_WRITE_EVENT_OVERRUN:
        if (remote)
        {
            stream->remote_overruns++;
        }

        break;

    case RIG_STREAM_WRITE_EVENT_UNDERRUN:
        if (remote)
        {
            stream->remote_underruns++;
        }

        break;

    default:
        break;
    }

    /* Push onto the FIFO; when full, overwriting the head slot drops the
     * oldest entry (head points at the oldest when count == depth). */
    if (stream->write_event_count >= RIG_STREAM_WRITE_EVENT_DEPTH)
    {
        stream->write_events_dropped++;
    }
    else
    {
        stream->write_event_count++;
    }

    stream->write_events[stream->write_event_head] = e;
    stream->write_event_head =
        (stream->write_event_head + 1) % RIG_STREAM_WRITE_EVENT_DEPTH;

    pthread_cond_signal(&stream->write_event_available);
    pthread_mutex_unlock(&stream->ringbuf.lock);
}


int HAMLIB_API rig_stream_wait_write_status(RIG *rig, rig_stream_t *stream,
        struct rig_stream_write_status *status, int timeout_ms)
{
    if (!rig || !stream || !status)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    if (!stream_type_is_tx(stream->type))
    {
        stream_guard_leave(rig, stream);
        return -RIG_ENAVAIL;
    }

    int ret = -RIG_ETIMEOUT;
    struct timespec ts;
    int have_deadline = 0;

    pthread_mutex_lock(&stream->ringbuf.lock);

    /* Counted so a concurrent rig_stream_close() waits for this call to exit
     * before destroying the condvar and freeing the stream. */
    stream->blocked_waiters++;

    if (timeout_ms > 0)
    {
        ts = stream_wait_deadline(stream, timeout_ms);
        have_deadline = 1;
    }

    for (;;)
    {
        if (stream->write_event_closing)
        {
            ret = -RIG_ENAVAIL;
            break;
        }

        if (stream->write_event_count > 0)
        {
            int idx = (stream->write_event_head - stream->write_event_count
                       + RIG_STREAM_WRITE_EVENT_DEPTH)
                      % RIG_STREAM_WRITE_EVENT_DEPTH;
            *status = stream->write_events[idx];
            stream->write_event_count--;
            ret = RIG_OK;
            break;
        }

        /* Events recorded before the failure are still delivered above; once
         * they are gone no new one can arrive. */
        if (stream->ringbuf.failed)
        {
            ret = -RIG_EIO;
            break;
        }

        if (timeout_ms == 0)
        {
            ret = -RIG_ETIMEOUT;
            break;
        }

        if (have_deadline)
        {
            if (pthread_cond_timedwait(&stream->write_event_available,
                                       &stream->ringbuf.lock, &ts) == ETIMEDOUT)
            {
                ret = -RIG_ETIMEOUT;
                break;
            }
        }
        else
        {
            pthread_cond_wait(&stream->write_event_available,
                              &stream->ringbuf.lock);
        }
    }

    if (--stream->blocked_waiters == 0 && stream->write_event_closing)
    {
        pthread_cond_signal(&stream->quiesced);
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);

    stream_guard_leave(rig, stream);
    return ret;
}


/* ------------------------------------------------------------------ */
/* Producer position                                                   */
/* ------------------------------------------------------------------ */

uint64_t HAMLIB_API rig_stream_get_samples_written(const rig_stream_t *stream)
{
    if (!stream)
    {
        return 0;
    }

    /* The fields are lock-protected; cast away const for the lock only. */
    struct rig_stream *s = (struct rig_stream *)stream;

    pthread_mutex_lock(&s->ringbuf.lock);
    uint64_t written = stream_samples_written_locked(s);
    pthread_mutex_unlock(&s->ringbuf.lock);

    return written;
}


/* ------------------------------------------------------------------ */
/* rig_stream_get_type / get_id                                        */
/* ------------------------------------------------------------------ */

rig_stream_type_t HAMLIB_API rig_stream_get_type(const rig_stream_t *stream)
{
    if (!stream)
    {
        return RIG_STREAM_TYPE_COUNT;
    }

    return stream->type;
}

int HAMLIB_API rig_stream_get_id(const rig_stream_t *stream)
{
    if (!stream)
    {
        return -1;
    }

    return stream->id;
}

int HAMLIB_API rig_stream_get_conversions(const rig_stream_t *stream)
{
    if (!stream)
    {
        return -RIG_EINVAL;
    }

    return stream->conversions;
}

int HAMLIB_API rig_stream_get_max_payload(const rig_stream_t *stream)
{
    if (!stream)
    {
        return -1;
    }

    return stream->max_payload;
}


/* ------------------------------------------------------------------ */
/* rig_stream_pause / resume                                           */
/* ------------------------------------------------------------------ */

int HAMLIB_API rig_stream_pause(RIG *rig, rig_stream_t *stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    /* Commit the frontend flag only if the backend hook succeeds, so a failed
     * pause does not leave the frontend suppressing reads while the device
     * keeps sending. */
    int ret = RIG_OK;

    if (STREAM_OP(rig, stream_pause))
    {
        ret = STREAM_OP(rig, stream_pause)(rig, stream);
    }

    if (ret == RIG_OK)
    {
        /* Mirror pause into the ring buffer for RX streams only: a reader
         * blocked inside stream_ringbuf_wait_data_locked() wakes immediately
         * instead of sleeping until close or charging a timeout underrun.
         * TX rings are drained by backend workers (e.g. Icom LAN TX) that
         * rely on stream_ringbuf_wait_data_locked() to wait for frames rather
         * than spinning or padding mid-frame on pause. Broadcast for both
         * directions so stream_tx_wait_locked() sees stream->paused. */
        pthread_mutex_lock(&stream->ringbuf.lock);
        stream->paused = 1;

        if (!stream_type_is_tx(stream->type))
        {
            stream->ringbuf.paused = 1;
        }

        pthread_cond_broadcast(&stream->ringbuf.data_available);
        pthread_mutex_unlock(&stream->ringbuf.lock);
    }

    stream_guard_leave(rig, stream);
    return ret;
}

int HAMLIB_API rig_stream_resume(RIG *rig, rig_stream_t *stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    int ret = RIG_OK;

    if (STREAM_OP(rig, stream_resume))
    {
        ret = STREAM_OP(rig, stream_resume)(rig, stream);
    }

    if (ret == RIG_OK)
    {
        pthread_mutex_lock(&stream->ringbuf.lock);
        stream->paused = 0;
        stream->ringbuf.paused = 0;
        pthread_mutex_unlock(&stream->ringbuf.lock);
    }

    stream_guard_leave(rig, stream);
    return ret;
}


/* ------------------------------------------------------------------ */
/* rig_stream_mute / unmute                                            */
/* ------------------------------------------------------------------ */

int HAMLIB_API rig_stream_mute(RIG *rig, rig_stream_t *stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    stream->muted = 1;
    stream_guard_leave(rig, stream);
    return RIG_OK;
}

int HAMLIB_API rig_stream_unmute(RIG *rig, rig_stream_t *stream)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    stream->muted = 0;
    stream_guard_leave(rig, stream);
    return RIG_OK;
}


/* ------------------------------------------------------------------ */
/* Metadata — internal helpers                                         */
/* ------------------------------------------------------------------ */

/* Coarse wire VFO id: 0 for Main/A-class VFOs, 1 for Sub/B-class. */
static uint8_t stream_vfo_to_id(vfo_t vfo)
{
    switch (vfo)
    {
    case RIG_VFO_B:
    case RIG_VFO_SUB:
    case RIG_VFO_MAIN_B:
    case RIG_VFO_SUB_A:
    case RIG_VFO_SUB_B:
    case RIG_VFO_SUB_C:
        return 1;

    default:
        return 0;
    }
}


static int cache_to_metadata(RIG *rig, rig_stream_t *stream,
                             struct rig_stream_metadata *meta)
{
    vfo_t vfo = (stream->vfo != RIG_VFO_NONE) ? stream->vfo : RIG_VFO_CURR;
    freq_t freq = 0;
    int cache_ms = 0;
    ptt_t ptt;
    int ptt_ms = 0;
    int timeout_ms = 0;

    memset(meta, 0, sizeof(*meta));

    /* Frequency via Hamlib's canonical VFO->cache-slot mapping.  This is a
     * non-blocking cache read — it never triggers rig I/O in the feeder. */
    rig_get_cache_freq(rig, vfo, &freq, &cache_ms);
    meta->vfo_freq = freq;
    meta->field_mask |= RIG_STREAM_META_VFO_FREQ;

    /* I/Q streams carry the RF window center.  Backends that tune the window
     * independently of the dial (panadapter DAX-IQ) set stream->center_freq;
     * otherwise the window tracks the VFO. */
    if (stream->type == RIG_STREAM_TYPE_IQ_RX
            || stream->type == RIG_STREAM_TYPE_IQ_TX)
    {
        /* Snapshot under ringbuf.lock: center_freq is a freq_t written by a
         * backend feeder thread, so an unlocked read could tear on 32-bit. */
        pthread_mutex_lock(&stream->ringbuf.lock);
        freq_t center = stream->center_freq;
        pthread_mutex_unlock(&stream->ringbuf.lock);

        meta->center_freq = (center != 0) ? center : freq;
        meta->field_mask |= RIG_STREAM_META_CENTER_FREQ;
    }

    rig_get_cache_ptt(rig, &ptt, &ptt_ms, &timeout_ms);
    meta->ptt = (ptt != RIG_PTT_OFF) ? 1 : 0;
    meta->field_mask |= RIG_STREAM_META_PTT;

    meta->vfo_id = stream_vfo_to_id(vfo);
    meta->field_mask |= RIG_STREAM_META_VFO_ID;

    return RIG_OK;
}


/* Compare two metadata structs, ignoring sample_index.
 * Returns 1 if any data field differs, 0 if identical. */
int stream_metadata_changed(const struct rig_stream_metadata *a,
                            const struct rig_stream_metadata *b)
{
    if (a->field_mask != b->field_mask)
    {
        return 1;
    }

    if (a->center_freq != b->center_freq)
    {
        return 1;
    }

    if (a->vfo_freq != b->vfo_freq)
    {
        return 1;
    }

    if (a->ptt != b->ptt)
    {
        return 1;
    }

    if (a->vfo_id != b->vfo_id)
    {
        return 1;
    }

    return 0;
}


/* ------------------------------------------------------------------ */
/* Metadata — public API                                               */
/* ------------------------------------------------------------------ */

int HAMLIB_API rig_stream_read_metadata(RIG *rig,
                                        rig_stream_t *stream,
                                        struct rig_stream_metadata *meta)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream || !meta)
    {
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    int ret = stream_type_is_rx(stream->type)
              ? cache_to_metadata(rig, stream, meta) : -RIG_EINVAL;
    stream_guard_leave(rig, stream);
    return ret;
}

int HAMLIB_API rig_stream_write_metadata(RIG *rig,
        rig_stream_t *stream,
        const struct rig_stream_metadata *meta)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig || !stream || !meta)
    {
        return -RIG_EINVAL;
    }

    /* Reject non-finite or out-of-range frequencies before anything applies
     * them: metadata can arrive from the wire (netrigctl/rigctld TX), and a
     * NaN/Inf/negative freq_t converted to an integer in rig_set_freq() or a
     * backend is undefined behaviour. Centralised so every apply path is
     * covered, including the backend hook below. */
    if ((meta->field_mask & RIG_STREAM_META_VFO_FREQ)
            && (!isfinite(meta->vfo_freq) || meta->vfo_freq <= 0))
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: rejecting invalid vfo_freq metadata\n", __func__);
        return -RIG_EINVAL;
    }

    if ((meta->field_mask & RIG_STREAM_META_CENTER_FREQ)
            && (!isfinite(meta->center_freq) || meta->center_freq <= 0))
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: rejecting invalid center_freq metadata\n", __func__);
        return -RIG_EINVAL;
    }

    if (stream_guard_enter(rig, stream) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    if (!stream_type_is_tx(stream->type))
    {
        stream_guard_leave(rig, stream);
        return -RIG_EINVAL;
    }

    int ret = RIG_OK;

    /* If backend has a metadata_apply hook, use it for timed commands */
    if (STREAM_OP(rig, stream_apply_metadata))
    {
        ret = STREAM_OP(rig, stream_apply_metadata)(rig, stream, meta);
        goto out;
    }

    /* Default: apply the metadata fields to the rig, targeting the stream's
     * own VFO (not RIG_VFO_CURR).  Backends override via stream_apply_metadata
     * for timed/device-specific behaviour. */
    vfo_t vfo = (stream->vfo != RIG_VFO_NONE) ? stream->vfo : RIG_VFO_CURR;

    if ((meta->field_mask & RIG_STREAM_META_VFO_ID) && vfo != RIG_VFO_CURR)
    {
        int r = rig_set_vfo(rig, vfo);

        if (r != RIG_OK)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: set_vfo failed: %d\n",
                      __func__, r);
        }
    }

    if ((meta->field_mask & RIG_STREAM_META_VFO_FREQ)
            && (!(stream->last_metadata.field_mask & RIG_STREAM_META_VFO_FREQ)
                || meta->vfo_freq != stream->last_metadata.vfo_freq))
    {
        ret = rig_set_freq(rig, vfo, meta->vfo_freq);

        if (ret != RIG_OK)
        {
            goto out;
        }
    }

    if ((meta->field_mask & RIG_STREAM_META_PTT)
            && (!(stream->last_metadata.field_mask & RIG_STREAM_META_PTT)
                || meta->ptt != stream->last_metadata.ptt))
    {
        ret = rig_set_ptt(rig, vfo,
                          meta->ptt ? RIG_PTT_ON : RIG_PTT_OFF);

        if (ret != RIG_OK)
        {
            goto out;
        }
    }

    stream->last_metadata = *meta;
    ret = RIG_OK;

out:
    stream_guard_leave(rig, stream);
    return ret;
}
