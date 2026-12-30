/*
 *  Hamlib streaming API tests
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

/* Frontend API unit tests for the Hamlib streaming subsystem. */
/* Uses a minimal stub backend for stream open/close and loopback. */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"
#include "stream.h"
#include "stream_convert.h"
#include <math.h>
#include "cache.h"
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <string.h>
#include <stddef.h>
#include <unistd.h>
#include <pthread.h>
#include <hamlib/rig.h>
#include "hamlib/rig_state.h"
#include "token.h"

/*
 * Stub backend: minimal rig_caps with stream capabilities.
 * stream_open just returns RIG_OK (ring buffer is pre-created by frontend).
 * No actual I/O thread — tests write/read the ring buffer directly.
 */

static int stub_stream_open_calls;

static int stub_stream_open(RIG *rig, struct rig_stream *stream)
{
    (void)rig;
    (void)stream;
    stub_stream_open_calls++;
    return RIG_OK;
}

static int stub_stream_close(RIG *rig, struct rig_stream *stream)
{
    (void)rig;
    (void)stream;
    return RIG_OK;
}

static int stub_rig_open(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

static int stub_rig_close(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

static int stub_set_freq_calls;
static freq_t stub_set_freq_last;

static int stub_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    (void)rig;
    (void)vfo;
    stub_set_freq_calls++;
    stub_set_freq_last = freq;
    return RIG_OK;
}

static int stub_rig_init(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

static int stub_rig_cleanup(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

/* Caps with streaming support */
static const struct rig_stream_caps stub_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_S16 | RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = { 8000, 48000, 0 },
        .channels = { 1, 2, 0 },
        .max_streams = 2,
    },
    {
        .type = RIG_STREAM_TYPE_IQ_RX,
        .formats = RIG_STREAM_FORMAT_IQ_CS16 | RIG_STREAM_FORMAT_IQ_CF32,
        .sample_rates = { 48000, 192000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    { 0 }  /* Terminator */
};

/* Mono-only audio and 2-channel coherent I/Q, for the channel-derivation
 * rules: audio widens to stereo (upmix), I/Q never fabricates channels. */
static const struct rig_stream_caps stub_mono_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = { 48000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    {
        .type = RIG_STREAM_TYPE_IQ_RX,
        .formats = RIG_STREAM_FORMAT_IQ_CF32,
        .sample_rates = { 48000, 0 },
        .channels = { 2, 0 },
        .max_streams = 1,
    },
    { 0 }  /* Terminator */
};

static struct rig_caps stub_caps_with_stream =
{
    .rig_model = 1,
    .model_name = "Stub Stream",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .set_freq = stub_set_freq,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};

/* A backend stream_read that stays "in flight" long enough to race a close. */
static volatile int slow_read_in_progress;
static volatile int slow_read_done;

static int stub_stream_read_slow(RIG *rig, struct rig_stream *stream,
                                 void *buffer, size_t buffer_size,
                                 size_t *bytes_read, int timeout_ms,
                                 struct rig_stream_read_info *info)
{
    (void)rig;
    (void)stream;
    (void)buffer;
    (void)buffer_size;
    (void)timeout_ms;
    (void)info;
    slow_read_in_progress = 1;
    usleep(100 * 1000);
    *bytes_read = 0;
    slow_read_done = 1;
    return RIG_OK;
}

static struct rig_caps stub_caps_slow_read =
{
    .rig_model = 3,
    .model_name = "Stub Slow Read",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
    .stream_read = stub_stream_read_slow,
};

/* Caps without streaming support */
static struct rig_caps stub_caps_no_stream =
{
    .rig_model = 2,
    .model_name = "Stub No Stream",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .set_freq = stub_set_freq,
};

static struct rig_caps stub_caps_mono_stream =
{
    .rig_model = 4,
    .model_name = "Stub Mono Stream",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_mono_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};

/* A non-contiguous native channel list: coherent I/Q hardware that opens
 * 1 or 4 channels but nothing in between. The list is exact — the
 * frontend never fills the gap, so 2 and 3 are simply not openable. */
static const struct rig_stream_caps stub_gap_channel_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_IQ_RX,
        .formats = RIG_STREAM_FORMAT_IQ_CF32,
        .sample_rates = { 48000, 0 },
        .channels = { 1, 4, 0 },
        .max_streams = 1,
    },
    { 0 }  /* Terminator */
};

static struct rig_caps stub_caps_gap_channel_stream =
{
    .rig_model = 6,
    .model_name = "Stub Gap Channels",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_gap_channel_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};

/* Codec (OPUS) alongside raw PCM, plus a codec-only entry. Codec formats
 * are opaque packet streams: native-only at open, and a codec-only entry
 * is served verbatim by derivation (no widening). */
static const struct rig_stream_caps stub_codec_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_S16 | RIG_STREAM_FORMAT_OPUS,
        .sample_rates = { 48000, 0 },
        .channels = { 1, 0 },
        .max_streams = 2,
    },
    {
        .type = RIG_STREAM_TYPE_AUDIO_TX,
        .formats = RIG_STREAM_FORMAT_OPUS,   /* codec-only entry */
        .sample_rates = { 48000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    { 0 }  /* Terminator */
};

static struct rig_caps stub_caps_codec_stream =
{
    .rig_model = 5,
    .model_name = "Stub Codec Stream",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_codec_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};

static const struct rig_stream_caps stub_unbounded_channel_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = { 48000, 0 },
        .channels = { 0 },
        .max_streams = 1,
    },
    { 0 }
};

static struct rig_caps stub_caps_unbounded_channel_stream =
{
    .rig_model = 7,
    .model_name = "Stub Unbounded Channels",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_unbounded_channel_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};


/* A native rate chosen so 8000 Hz is just outside libsamplerate's
 * single-stage ratio range while nearby standard and arbitrary rates remain
 * reachable. Both directions exercise RX downsampling and TX upsampling. */
static const struct rig_stream_caps stub_ratio_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = { 2056000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    {
        .type = RIG_STREAM_TYPE_AUDIO_TX,
        .formats = RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = { 2056000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    { 0 }
};

static struct rig_caps stub_caps_ratio_stream =
{
    .rig_model = 7,
    .model_name = "Stub Ratio Stream",
    .mfg_name = "Test",
    .version = "1.0",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 1000,
    .retry = 0,
    .stream_caps = stub_ratio_stream_caps,
    .rig_init = stub_rig_init,
    .rig_cleanup = stub_rig_cleanup,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .stream_open = stub_stream_open,
    .stream_close = stub_stream_close,
};

/* Helper: set up a RIG with the given caps, call rig_open-equivalent init. */
static RIG *setup_rig(struct rig_caps *caps)
{
    /* Use rig_init_new for proper allocation matching the caps.
     * Since our stub uses RIG_PORT_NONE, rig_open should succeed. */
    rig_register(caps);
    RIG *rig = rig_init(caps->rig_model);

    if (!rig)
    {
        return NULL;
    }

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        return NULL;
    }

    return rig;
}

static void teardown_rig(RIG *rig)
{
    if (rig)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }
}


/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

/* True if rate appears in a 0-terminated caps rate list. */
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

void test_get_stream_caps_none(void)
{
    RIG *rig = setup_rig(&stub_caps_no_stream);
    TEST_ASSERT(rig != NULL);

    int count = rig_stream_caps_count(rig);
    TEST_CHECK(count == 0);
    TEST_MSG("Expected 0 caps, got %d", count);
    TEST_CHECK(rig_stream_caps_at(rig, 0) == NULL);

    teardown_rig(rig);
}

void test_get_stream_caps(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    int count = rig_stream_caps_count(rig);
    TEST_CHECK(count == 2);
    TEST_MSG("Expected 2 caps, got %d", count);

    const struct rig_stream_caps *c0 = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *c1 = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(c0 != NULL && c1 != NULL);

    TEST_CHECK(c0->type == RIG_STREAM_TYPE_AUDIO_RX);
    TEST_CHECK(c0->formats & RIG_STREAM_FORMAT_PCM_S16);
    /* The served list is the effective set (sorted, possibly widened by
     * the resampler rules); the declared rates are in it, and the native
     * view preserves the declaration verbatim. */
    TEST_CHECK(rate_in_list(c0->sample_rates, 8000));
    TEST_CHECK(rate_in_list(c0->sample_rates, 48000));
    TEST_CHECK(c0->native_sample_rates[0] == 8000);
    TEST_CHECK(c0->native_sample_rates[1] == 48000);
    TEST_CHECK(c0->native_sample_rates[2] == 0);

    TEST_CHECK(c1->type == RIG_STREAM_TYPE_IQ_RX);
    TEST_CHECK(c1->formats & RIG_STREAM_FORMAT_IQ_CS16);

    /* Out-of-range indices return NULL (the borrow accessor's bound). */
    TEST_CHECK(rig_stream_caps_at(rig, 2) == NULL);
    TEST_CHECK(rig_stream_caps_at(rig, -1) == NULL);

    teardown_rig(rig);
}

/* The app-visible caps are the derived view: classic fields widened to the
 * effective set, native_* preserving the backend's declaration. Rules per
 * HAMLIB_STREAMING_FORMAT_CONVERSION.md section 3.4. */
void test_caps_derived_formats(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *audio = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *iq = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(audio != NULL && iq != NULL);

    /* Native view == declaration, exactly. */
    TEST_CHECK(audio->native_formats == (RIG_STREAM_FORMAT_PCM_S16
                                         | RIG_STREAM_FORMAT_PCM_F32));
    TEST_CHECK(iq->native_formats == (RIG_STREAM_FORMAT_IQ_CS16
                                      | RIG_STREAM_FORMAT_IQ_CF32));

    /* Effective view: the whole family is reachable... */
    TEST_CHECK(audio->formats & RIG_STREAM_FORMAT_PCM_S8);
    TEST_CHECK(audio->formats & RIG_STREAM_FORMAT_PCM_U8);
    TEST_CHECK(iq->formats & RIG_STREAM_FORMAT_IQ_CS8);
    TEST_CHECK(iq->formats & RIG_STREAM_FORMAT_IQ_CU8);

    /* ...but families do not leak into each other, and codec formats are
     * not fabricated. */
    TEST_CHECK(!(audio->formats & RIG_STREAM_FORMAT_IQ_CF32));
    TEST_CHECK(!(audio->formats & RIG_STREAM_FORMAT_OPUS));
    TEST_CHECK(!(iq->formats & RIG_STREAM_FORMAT_PCM_S16));

    teardown_rig(rig);
}

void test_caps_derived_rates(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *audio = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *iq = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(audio != NULL && iq != NULL);

    /* Native rates always present in the effective list. */
    TEST_CHECK(rate_in_list(audio->sample_rates, 8000));
    TEST_CHECK(rate_in_list(audio->sample_rates, 48000));
    TEST_CHECK(rate_in_list(iq->sample_rates, 192000));

#ifdef HAVE_SAMPLERATE
    /* Curated standards bounded by the largest native rate. */
    TEST_CHECK(rate_in_list(audio->sample_rates, 44100));
    TEST_CHECK(rate_in_list(audio->sample_rates, 24000));
    /* Integer divisions of native rates (exact results only):
     * 48000/5 and 48000/10 are not curated standards. */
    TEST_CHECK(rate_in_list(audio->sample_rates, 9600));
    TEST_CHECK(rate_in_list(audio->sample_rates, 4800));
    /* Audio is bounded by the largest native rate. */
    TEST_CHECK(!rate_in_list(audio->sample_rates, 96000));

    /* I/Q: downward only — nothing above native, curated strictly below
     * the largest native rate, integer divisions included. */
    TEST_CHECK(rate_in_list(iq->sample_rates, 96000));   /* curated, /2 */
    TEST_CHECK(rate_in_list(iq->sample_rates, 38400));   /* 192000/5 */
    TEST_CHECK(rate_in_list(iq->sample_rates, 19200));   /* 192000/10 */

    /* Sorted ascending. */
    for (int i = 1; i < HAMLIB_MAX_STREAM_RATES
            && audio->sample_rates[i] != 0; i++)
    {
        TEST_CHECK(audio->sample_rates[i] > audio->sample_rates[i - 1]);
    }

#else
    /* Without the resampler the effective rates equal the native rates. */
    TEST_CHECK(audio->sample_rates[0] == 8000);
    TEST_CHECK(audio->sample_rates[1] == 48000);
    TEST_CHECK(audio->sample_rates[2] == 0);
    TEST_CHECK(iq->sample_rates[0] == 48000);
    TEST_CHECK(iq->sample_rates[1] == 192000);
    TEST_CHECK(iq->sample_rates[2] == 0);
#endif

    teardown_rig(rig);
}

void test_stream_frame_geometry_limits(void)
{
    RIG *rig = setup_rig(&stub_caps_unbounded_channel_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->sample_rate = 48000;
    cfg->channels = INT_MAX;
    cfg->buffer_bytes = 4096;

    rig_stream_t *stream = NULL;
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
    TEST_CHECK(stream == NULL);

    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->channels = INT_MAX / 4;
    cfg->buffer_bytes = 0;
    cfg->buffer_duration_ms = UINT_MAX;
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
    TEST_CHECK(stream == NULL);

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

void test_stream_buffer_geometry_limits(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_state *ss = STATE(rig)->stream_state;
    TEST_ASSERT(ss != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    const struct
    {
        rig_stream_format_t format;
        size_t buffer_bytes;
        uint32_t duration_ms;
    } cases[] =
    {
        { RIG_STREAM_FORMAT_PCM_S16, STREAM_RINGBUF_MAX_CAPACITY + 1, 0 },
        { RIG_STREAM_FORMAT_PCM_S16, SIZE_MAX, 0 },
        { RIG_STREAM_FORMAT_OPUS, STREAM_RINGBUF_MAX_CAPACITY + 1, 0 },
        { RIG_STREAM_FORMAT_OPUS, SIZE_MAX, 0 },
#if SIZE_MAX == UINT32_MAX
        /* Both derived sizes fit size_t but cannot round up to a ring. */
        { RIG_STREAM_FORMAT_PCM_S16, 0, 30000000 },
        { RIG_STREAM_FORMAT_OPUS, 0, 20000000 },
#endif
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        cfg->format = cases[i].format;
        cfg->buffer_bytes = cases[i].buffer_bytes;
        cfg->buffer_duration_ms = cases[i].duration_ms;
        int next_id = ss->stream_next_id[cfg->type];
        int open_calls = stub_stream_open_calls;
        rig_stream_t *stream = NULL;

        TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
        TEST_MSG("case %zu", i);
        TEST_CHECK(stream == NULL);
        TEST_CHECK(ss->stream_next_id[cfg->type] == next_id);
        TEST_CHECK(stub_stream_open_calls == open_calls);
    }

    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->buffer_bytes = 4096;
    cfg->buffer_duration_ms = 0;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    TEST_CHECK(stream->ringbuf.capacity == 4096);
    rig_stream_close(rig, stream);

    /* A native raw-sample stream with buffer_bytes smaller than one frame
     * must still allocate at least one full frame of ring capacity. */
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->buffer_bytes = 1;
    cfg->buffer_duration_ms = 0;
    stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    TEST_CHECK(stream->ringbuf.capacity >= (size_t)stream->frame_bytes);
    rig_stream_close(rig, stream);

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}


void test_rate_ratio_limits(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *rx = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *tx = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(rx != NULL && tx != NULL);

#ifdef HAVE_SAMPLERATE
    TEST_CHECK(!rate_in_list(rx->sample_rates, 8000));
    TEST_CHECK(!rate_in_list(tx->sample_rates, 8000));
    TEST_CHECK(rate_in_list(rx->sample_rates, 11025));
    TEST_CHECK(rate_in_list(tx->sample_rates, 11025));
#endif

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;

    static const rig_stream_type_t types[] =
    {
        RIG_STREAM_TYPE_AUDIO_RX,
        RIG_STREAM_TYPE_AUDIO_TX,
    };
    static const struct
    {
        int rate;
        int expected;
    } cases[] =
    {
        { 8000, -RIG_EINVAL },
#ifdef HAVE_SAMPLERATE
        { 22222, RIG_OK },
#else
        { 22222, -RIG_EINVAL },
#endif
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        cfg->sample_rate = cases[i].rate;

        for (size_t j = 0; j < sizeof(types) / sizeof(types[0]); j++)
        {
            rig_stream_t *stream = NULL;
            cfg->type = types[j];
            int ret = rig_stream_open(rig, cfg, &stream);
            TEST_CHECK(ret == cases[i].expected);

            if (ret == RIG_OK)
            {
                TEST_ASSERT(stream != NULL);
                TEST_CHECK(rig_stream_get_conversions(stream)
                           == RIG_STREAM_CONV_RATE);

                if (types[j] == RIG_STREAM_TYPE_AUDIO_TX)
                {
                    float input[1024] = { 0 };
                    size_t written = 0;
                    TEST_CHECK(rig_stream_write(rig, stream, input,
                                                sizeof(input), &written,
                                                0, NULL) == RIG_OK);
                    TEST_CHECK(written == sizeof(input));
                }

                rig_stream_close(rig, stream);
            }
            else
            {
                TEST_CHECK(stream == NULL);
            }
        }
    }

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

static void test_tx_rate_above_native(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session[2];
    memcpy(session, stub_ratio_stream_caps, sizeof(session));
    session[0].sample_rates[0] = 12000;
    session[1].sample_rates[0] = 12000;
    TEST_ASSERT(stream_set_session_caps(rig, session, 2) == RIG_OK);

    const struct rig_stream_caps *rx = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *tx = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(rx != NULL && tx != NULL);
    TEST_CHECK(!rate_in_list(rx->sample_rates, 48000));
    TEST_CHECK(tx->native_sample_rates[0] == 12000);
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(rate_in_list(tx->sample_rates, 48000));
#else
    TEST_CHECK(!rate_in_list(tx->sample_rates, 48000));
#endif

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->channels = 1;
    cfg->sample_rate = 48000;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, cfg, &stream);
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(ret == RIG_OK);

    if (ret == RIG_OK)
    {
        TEST_CHECK(stream->backend_config.sample_rate == 12000);
        TEST_CHECK(rig_stream_get_conversions(stream) == RIG_STREAM_CONV_RATE);
        rig_stream_close(rig, stream);
    }

#else
    TEST_CHECK(ret == -RIG_EINVAL);
#endif
    cfg->require_native = RIG_STREAM_CONV_RATE;
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_ENAVAIL);
#else
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
#endif
    cfg->require_native = 0;
    cfg->sample_rate = 12000 * 257;
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->sample_rate = 48000;
    TEST_CHECK(rig_stream_open(rig, cfg, &stream) == -RIG_EINVAL);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

#ifdef HAVE_SAMPLERATE
static void check_converted_tx_drain_and_cancel(RIG *rig, int app_rate,
        int native_rate)
{
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.sample_rates[0] = native_rate;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig,
            "stream_resample_quality"), "fast") == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->channels = 1;
    cfg->sample_rate = app_rate;
    cfg->buffer_bytes = 64;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    float input[4096], expected[16384], output[16384];

    for (int i = 0; i < 4096; ++i) { input[i] = (float)(0.5 * sin(i * 0.03)); }

    size_t expected_frames = sizeof(expected) / sizeof(expected[0]);
    TEST_ASSERT(rig_stream_resample(input, app_rate, expected, native_rate,
                                    4096, &expected_frames, 1, RIG_RESAMPLE_FAST) == 0);
    TEST_ASSERT(expected_frames == (size_t)4096 * native_rate / app_rate);
    size_t output_bytes = expected_frames * sizeof(float);

    for (int segment = 0; segment < 3; ++segment)
    {
        size_t accepted = 0, received = 0;
        int partial = 0;
        struct rig_stream_write_info end = { .flags = RIG_STREAM_TIME_FLAG_EOB };

        for (int i = 0; i < 10000 && accepted < sizeof(input); ++i)
        {
            size_t written = 0;
            size_t remaining = sizeof(input) - accepted;
            int ret = rig_stream_write(rig, stream,
                                       (unsigned char *)input + accepted, remaining,
                                       &written, 0, segment == 1 ? &end : NULL);
            TEST_ASSERT(ret == RIG_OK || ret == -RIG_ETIMEOUT);
            TEST_ASSERT(written <= remaining);
            partial |= written < remaining;
            accepted += written;
            TEST_ASSERT(received < output_bytes);
            received += stream_ringbuf_read(&stream->ringbuf,
                                            (unsigned char *)output + received, output_bytes - received, 0);
        }

        TEST_CHECK(partial);
        TEST_CHECK(accepted == sizeof(input));
        int ret = -RIG_ETIMEOUT;

        for (int i = 0; i < 10000 && ret == -RIG_ETIMEOUT; ++i)
        {
            ret = rig_stream_drain(rig, stream, 0);
            TEST_ASSERT(ret == RIG_OK || ret == -RIG_ETIMEOUT);
            size_t pending = stream_ringbuf_available(&stream->ringbuf);
            TEST_ASSERT(pending <= output_bytes - received);

            if (pending)
            {
                received += stream_ringbuf_read(&stream->ringbuf,
                                                (unsigned char *)output + received, pending, 0);
            }
        }

        TEST_CHECK(ret == RIG_OK);
        TEST_ASSERT(received == output_bytes);

        for (size_t i = 0; i < received / sizeof(float); ++i)
        {
            TEST_CHECK(fabs(output[i] - expected[i]) < 0.00001);
        }

        TEST_CHECK(rig_stream_drain(rig, stream, 0) == RIG_OK);
        TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == 0);

        if (segment == 1)
        {
            struct rig_stream_tx_target target;
            TEST_ASSERT(rig_stream_pop_tx_target(stream, UINT64_MAX, &target) == 1);
            TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB);
            TEST_CHECK(target.sample_index == 2 * expected_frames);
            TEST_CHECK(rig_stream_pop_tx_target(stream, UINT64_MAX, &target) == 0);
            size_t written = 0;
            TEST_ASSERT(rig_stream_write(rig, stream, input, sizeof(input),
                                         &written, 0, NULL) == RIG_OK);
            TEST_CHECK(written > 0 && written < sizeof(input));
            TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
            TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
            TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == 0);
        }
    }

    rig_stream_close(rig, stream);
    rig_stream_config_free(cfg);
}

static void test_converted_tx_drain_and_cancel(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    check_converted_tx_drain_and_cancel(rig, 48000, 12000);
    check_converted_tx_drain_and_cancel(rig, 12000, 48000);
    teardown_rig(rig);
}
#endif

void test_caps_derived_channels(void)
{
    RIG *rig = setup_rig(&stub_caps_mono_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *audio = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *iq = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(audio != NULL && iq != NULL);

    /* Mono-only audio hardware: effective gains stereo via upmix... */
    TEST_CHECK(audio->native_channels[0] == 1
               && audio->native_channels[1] == 0);
    TEST_CHECK(audio->channels[0] == 1 && audio->channels[1] == 2
               && audio->channels[2] == 0);

    /* ...but the I/Q list is exact: coherent channels never widen, so a
     * 2-channel-only declaration serves 2 channels and nothing else. */
    TEST_CHECK(iq->native_channels[0] == 2 && iq->native_channels[1] == 0);
    TEST_CHECK(iq->channels[0] == 2 && iq->channels[1] == 0);

    teardown_rig(rig);
}

/* A native channel list need not be contiguous, and it is exact: the
 * effective list equals the declared list (no audio count present, so
 * no mono<->stereo widening either), a listed count opens native, and
 * every unlisted count — inside the gap or above the maximum — is
 * refused. */
void test_channel_list_exact(void)
{
    RIG *rig = setup_rig(&stub_caps_gap_channel_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *iq = rig_stream_caps_at(rig, 0);
    TEST_ASSERT(iq != NULL);

    /* Native {1,4} preserved and served verbatim as the effective set. */
    TEST_CHECK(iq->native_channels[0] == 1 && iq->native_channels[1] == 4
               && iq->native_channels[2] == 0);
    TEST_CHECK(iq->channels[0] == 1 && iq->channels[1] == 4
               && iq->channels[2] == 0);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_IQ_RX;
    cfg->format = RIG_STREAM_FORMAT_IQ_CF32;
    cfg->sample_rate = 48000;

    /* Listed counts open native. */
    rig_stream_t *stream = NULL;
    cfg->channels = 4;
    int ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("native 4-channel open returned %d", ret);

    if (ret == RIG_OK)
    {
        TEST_CHECK(rig_stream_get_conversions(stream)
                   == RIG_STREAM_CONV_NONE);
        rig_stream_close(rig, stream);
    }

    /* Unlisted counts are refused — in the gap and above the maximum. */
    for (int want = 2; want <= 3; want++)
    {
        cfg->channels = want;
        stream = NULL;
        ret = rig_stream_open(rig, cfg, &stream);
        TEST_CHECK(ret == -RIG_EINVAL);
        TEST_MSG("%d-channel open: got %d, expected %d",
                 want, ret, -RIG_EINVAL);
    }

    cfg->channels = 5;
    stream = NULL;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("5-channel open: got %d, expected %d", ret, -RIG_EINVAL);

    /* Listed counts still open under require_native. */
    cfg->channels = 1;
    cfg->require_native = RIG_STREAM_CONV_ALL;
    stream = NULL;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("require_native native-count open returned %d", ret);

    if (ret == RIG_OK)
    {
        TEST_CHECK(rig_stream_get_conversions(stream)
                   == RIG_STREAM_CONV_NONE);
        rig_stream_close(rig, stream);
    }

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

/* Codec formats are opaque packet streams: a codec open must match the
 * native declaration exactly (no conversion stage applies) and always
 * reports a native stream, while raw formats in the same entry keep the
 * normal conversion rules. Applies to any format outside the raw PCM/I/Q
 * family masks, present or future. */
void test_codec_format_native_only(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    rig_stream_t *stream = NULL;

    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    int ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("native codec open returned %d", ret);

    if (ret == RIG_OK)
    {
        TEST_CHECK(rig_stream_get_conversions(stream)
                   == RIG_STREAM_CONV_NONE);
        rig_stream_close(rig, stream);
    }

    /* Non-native rate: clean -RIG_EINVAL even where a raw format would
     * be resampled (24000 divides 48000 exactly). */
    cfg->sample_rate = 24000;
    stream = NULL;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("codec at non-native rate: got %d, expected %d",
             ret, -RIG_EINVAL);

    /* Non-native channel count: the audio mono<->stereo map does not
     * apply to packets. */
    cfg->sample_rate = 48000;
    cfg->channels = 2;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("codec at non-native channels: got %d, expected %d",
             ret, -RIG_EINVAL);

    /* The raw family in the same entry still converts: stereo S16 is
     * served through the mono->stereo channel map. */
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("raw stereo open returned %d", ret);

    if (ret == RIG_OK)
    {
        TEST_CHECK(rig_stream_get_conversions(stream)
                   == RIG_STREAM_CONV_CHANNELS);
        rig_stream_close(rig, stream);
    }

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

/* Codec-frame API semantics against the stub backend (no data threads):
 * frames produced with the internal backend API come back through
 * rig_stream_read() one whole frame per call with exact index/duration
 * reporting; undersized buffers consume nothing; oversized frames are
 * refused; a full ring drops the newest frame with overrun accounting. */
void test_codec_frame_read_api(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 4096;   /* small, deterministic codec ring */

    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK && st != NULL);
    rig_stream_config_free(cfg);

    uint8_t f1[100], f2[200], buf[2048];

    for (int i = 0; i < 200; i++)
    {
        if (i < 100) { f1[i] = (uint8_t)i; }

        f2[i] = (uint8_t)(100 + i);
    }

    TEST_CHECK(stream_backend_write_frame(st, f1, sizeof(f1), 480)
               == (ssize_t)sizeof(f1));
    TEST_CHECK(stream_backend_write_frame(st, f2, sizeof(f2), 480)
               == (ssize_t)sizeof(f2));
    TEST_CHECK(rig_stream_get_samples_written(st) == 960);

    size_t got = 0;
    struct rig_stream_read_info info;

    TEST_CHECK(rig_stream_read(rig, st, buf, sizeof(buf), &got, 100,
                               &info) == RIG_OK);
    TEST_CHECK(got == sizeof(f1));
    TEST_CHECK(memcmp(buf, f1, sizeof(f1)) == 0);
    TEST_CHECK(info.sample_index == 0);
    TEST_CHECK(info.codec_frame_samples == 480);
    TEST_MSG("frame 1: got %lu bytes, index %llu, dur %u",
             (unsigned long)got,
             (unsigned long long)info.sample_index,
             info.codec_frame_samples);

    /* Undersized buffer: refused, frame 2 stays queued intact. */
    TEST_CHECK(rig_stream_read(rig, st, buf, 100, &got, 100, &info)
               == -RIG_EINVAL);

    TEST_CHECK(rig_stream_read(rig, st, buf, sizeof(buf), &got, 100,
                               &info) == RIG_OK);
    TEST_CHECK(got == sizeof(f2));
    TEST_CHECK(memcmp(buf, f2, sizeof(f2)) == 0);
    TEST_CHECK(info.sample_index == 480);
    TEST_CHECK(info.codec_frame_samples == 480);

    /* A frame beyond max_payload is impossible on the wire: refused. */
    static uint8_t big[4000];
    TEST_CHECK(stream_backend_write_frame(st, big, sizeof(big), 480)
               == -RIG_EINVAL);

    /* Drop-newest: overfill the 4096-byte ring with 200-byte frames. */
    int drops = 0;

    for (int i = 0; i < 40; i++)
    {
        if (stream_backend_write_frame(st, f2, sizeof(f2), 480) == 0)
        {
            drops++;
        }
    }

    TEST_CHECK(drops > 0);
    TEST_MSG("expected drops on a full 4096-byte ring, got %d", drops);

    struct rig_stream_stats stats;
    TEST_CHECK(rig_stream_get_stats(rig, st, &stats) == RIG_OK);
    TEST_CHECK(stats.overruns == (uint32_t)drops);
    TEST_MSG("overruns %u, drops %d", stats.overruns, drops);
    TEST_CHECK(stats.dropped_samples_overrun == (uint64_t)drops * 480);
    /* Frames produced = the two consumed at the top plus the accepted
     * portion of the overfill (dropped frames never count). */
    TEST_CHECK(stats.codec_frames == (uint64_t)(2 + 40 - drops));
    TEST_MSG("codec_frames %llu, expected %d",
             (unsigned long long)stats.codec_frames, 2 + 40 - drops);
    TEST_CHECK(rig_stream_get_samples_written(st) == (2 + 40) * 480);

    /* Drain, then produce one more frame: its start index sits past the
     * dropped-frame hole and the read reports the loss. */
    while (rig_stream_read(rig, st, buf, sizeof(buf), &got, 0,
                           &info) == RIG_OK)
    {
    }

    TEST_CHECK(stream_backend_write_frame(st, f1, sizeof(f1), 480)
               == (ssize_t)sizeof(f1));
    TEST_CHECK(rig_stream_read(rig, st, buf, sizeof(buf), &got, 100,
                               &info) == RIG_OK);
    TEST_CHECK(info.dropped_samples == (uint32_t)drops * 480);
    TEST_CHECK(info.sample_index == (2 + 40) * 480);
    TEST_MSG("dropped_samples %u", info.dropped_samples);
    TEST_CHECK((info.drop_flags & RIG_STREAM_DROP_OVERRUN) != 0);

    rig_stream_close(rig, st);
    teardown_rig(rig);
}


/* Codec-frame TX path: rig_stream_write() carries one whole frame per
 * call with the app-declared duration; the backend dequeues records with
 * exact metadata; a full ring blocks up to the timeout instead of
 * dropping or overwriting. */
void test_codec_frame_write_api(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 1024;   /* tiny ring to exercise the timeout */

    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK && st != NULL);
    rig_stream_config_free(cfg);

    uint8_t frame[180], buf[2048];

    for (int i = 0; i < (int)sizeof(frame); i++)
    {
        frame[i] = (uint8_t)(i ^ 0x5A);
    }

    struct rig_stream_write_info winfo;

    memset(&winfo, 0, sizeof(winfo));
    winfo.codec_frame_samples = 480;

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, st, frame, sizeof(frame), &written,
                                100, &winfo) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_get_samples_written(st) == 480);

    size_t len = 0;
    uint32_t dur = 0;
    uint64_t idx = 1;
    TEST_CHECK(stream_backend_read_frame(st, buf, sizeof(buf), &len, &dur,
                                         &idx, 100) == RIG_OK);
    TEST_CHECK(len == sizeof(frame));
    TEST_CHECK(memcmp(buf, frame, sizeof(frame)) == 0);
    TEST_CHECK(dur == 480);
    TEST_CHECK(idx == 0);

    /* Undersized consumer cap: refused, record left queued. */
    TEST_CHECK(rig_stream_write(rig, st, frame, sizeof(frame), &written,
                                100, &winfo) == RIG_OK);
    TEST_CHECK(stream_backend_read_frame(st, buf, 50, &len, &dur, &idx,
                                         100) == -RIG_EINVAL);
    TEST_CHECK(stream_backend_read_frame(st, buf, sizeof(buf), &len, &dur,
                                         &idx, 100) == RIG_OK);
    TEST_CHECK(idx == 480);

    /* Fill the 1024-byte ring (5 x 192-byte records fit), then the next
     * write times out — never dropped, never overwritten, no overrun
     * accounting. */
    int accepted = 0, ret;

    do
    {
        ret = rig_stream_write(rig, st, frame, sizeof(frame), &written,
                               20, &winfo);

        if (ret == RIG_OK)
        {
            accepted++;
        }
    }
    while (ret == RIG_OK && accepted < 20);

    TEST_CHECK(ret == -RIG_ETIMEOUT);
    TEST_MSG("expected -RIG_ETIMEOUT on the full ring, got %d", ret);
    TEST_CHECK(accepted > 0 && accepted < 20);

    struct rig_stream_stats stats;
    TEST_CHECK(rig_stream_get_stats(rig, st, &stats) == RIG_OK);
    TEST_CHECK(stats.overruns == 0);
    TEST_CHECK(stats.dropped_samples_overrun == 0);
    TEST_CHECK(stats.codec_frames == (uint64_t)(2 + accepted));
    TEST_CHECK(rig_stream_get_samples_written(st)
               == (uint64_t)(2 + accepted) * 480);
    TEST_CHECK(written == 0);

    for (int i = 0; i < accepted; i++)
    {
        TEST_CHECK(stream_backend_read_frame(st, buf, sizeof(buf), &len,
                                             &dur, &idx, 100) == RIG_OK);
        TEST_CHECK(idx == (uint64_t)(2 + i) * 480);
    }

    TEST_CHECK(rig_stream_write(rig, st, frame, sizeof(frame), &written,
                                100, &winfo) == RIG_OK);
    TEST_CHECK(stream_backend_read_frame(st, buf, sizeof(buf), &len, &dur,
                                         &idx, 100) == RIG_OK);
    TEST_CHECK(idx == (uint64_t)(2 + accepted) * 480);
    TEST_CHECK(rig_stream_get_stats(rig, st, &stats) == RIG_OK);
    TEST_CHECK(stats.codec_frames == (uint64_t)(3 + accepted));
    TEST_CHECK(rig_stream_get_samples_written(st)
               == (uint64_t)(3 + accepted) * 480);

    rig_stream_close(rig, st);
    teardown_rig(rig);
}


enum { CODEC_PUBLICATION_FRAMES = 4096 };

struct codec_publication_ctx
{
    rig_stream_t *stream;
    pthread_mutex_t lock;
    pthread_cond_t consumed;
    uint32_t acknowledged;
    int stop;
    int failed;
};

static void *codec_publication_producer(void *arg)
{
    struct codec_publication_ctx *ctx = arg;

    for (uint32_t frame = 0; frame < CODEC_PUBLICATION_FRAMES; frame++)
    {
        if (stream_backend_write_frame(ctx->stream, &frame, sizeof(frame),
                                       480) != (ssize_t)sizeof(frame))
        {
            ctx->failed = 1;
            break;
        }

        pthread_mutex_lock(&ctx->lock);

        while (ctx->acknowledged <= frame && !ctx->stop)
        {
            pthread_cond_wait(&ctx->consumed, &ctx->lock);
        }

        int stop = ctx->stop;
        pthread_mutex_unlock(&ctx->lock);

        if (stop)
        {
            break;
        }
    }

    return NULL;
}


/* Receiving a frame must imply that its production is already observable. */
void test_codec_frame_publication(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK && st != NULL);
    rig_stream_config_free(cfg);

    struct codec_publication_ctx ctx = { .stream = st };
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.consumed, NULL);
    pthread_t producer;
    TEST_ASSERT(pthread_create(&producer, NULL, codec_publication_producer,
                               &ctx) == 0);

    for (uint32_t frame = 0; frame < CODEC_PUBLICATION_FRAMES; frame++)
    {
        uint32_t payload = UINT32_MAX;
        size_t got = 0;
        struct rig_stream_read_info info;
        int ret = rig_stream_read(rig, st, &payload, sizeof(payload), &got,
                                  2000, &info);

        if (!TEST_CHECK(ret == RIG_OK))
        {
            break;
        }

        /* Inspect before acknowledging: producer completion must not be
         * what makes the consumed frame's accounting visible. */
        struct rig_stream_stats stats;
        TEST_CHECK(rig_stream_get_stats(rig, st, &stats) == RIG_OK);
        uint64_t position = rig_stream_get_samples_written(st);
        TEST_CHECK(stats.codec_frames >= (uint64_t)frame + 1);
        TEST_MSG("read frame %u, codec_frames %llu", frame,
                 (unsigned long long)stats.codec_frames);
        TEST_CHECK(position >= info.sample_index + info.codec_frame_samples);
        TEST_MSG("read frame %u, producer position %llu", frame,
                 (unsigned long long)position);
        TEST_CHECK(got == sizeof(payload) && payload == frame);
        TEST_CHECK(info.sample_index == (uint64_t)frame * 480);
        TEST_CHECK(info.codec_frame_samples == 480);

        pthread_mutex_lock(&ctx.lock);
        ctx.acknowledged = frame + 1;
        pthread_cond_signal(&ctx.consumed);
        pthread_mutex_unlock(&ctx.lock);
    }

    pthread_mutex_lock(&ctx.lock);
    ctx.stop = 1;
    pthread_cond_signal(&ctx.consumed);
    pthread_mutex_unlock(&ctx.lock);
    pthread_join(producer, NULL);
    TEST_CHECK(ctx.failed == 0);
    TEST_CHECK(ctx.acknowledged == CODEC_PUBLICATION_FRAMES);
    struct rig_stream_stats stats;
    TEST_CHECK(rig_stream_get_stats(rig, st, &stats) == RIG_OK);
    TEST_CHECK(stats.codec_frames == CODEC_PUBLICATION_FRAMES);
    TEST_CHECK(stats.overruns == 0);
    TEST_CHECK(rig_stream_get_samples_written(st)
               == (uint64_t)CODEC_PUBLICATION_FRAMES * 480);
    pthread_cond_destroy(&ctx.consumed);
    pthread_mutex_destroy(&ctx.lock);
    rig_stream_close(rig, st);
    teardown_rig(rig);
}


/* A codec-only caps entry is served verbatim: derivation must not widen
 * formats, rates or channels it cannot serve. */
void test_caps_codec_only_not_widened(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *mixed = rig_stream_caps_at(rig, 0);
    const struct rig_stream_caps *codec = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(mixed != NULL && codec != NULL);

    /* Mixed entry: PCM family widened, the codec bit passes through. */
    TEST_CHECK((mixed->formats & RIG_STREAM_FORMAT_PCM_F32) != 0);
    TEST_CHECK((mixed->formats & RIG_STREAM_FORMAT_OPUS) != 0);

    /* Codec-only entry: exactly what the backend declared. */
    TEST_CHECK(codec->formats == RIG_STREAM_FORMAT_OPUS);
    TEST_MSG("codec-only formats: got 0x%x", (unsigned)codec->formats);
    TEST_CHECK(codec->sample_rates[0] == 48000);
    TEST_CHECK(codec->sample_rates[1] == 0);
    TEST_MSG("codec-only rate list must stay native (got second rate %d)",
             codec->sample_rates[1]);
    TEST_CHECK(codec->channels[0] == 1 && codec->channels[1] == 0);

    /* Native view mirrors the declaration as usual. */
    TEST_CHECK(codec->native_formats == RIG_STREAM_FORMAT_OPUS);
    TEST_CHECK(codec->native_sample_rates[0] == 48000);
    TEST_CHECK(codec->native_channels[0] == 1
               && codec->native_channels[1] == 0);

    teardown_rig(rig);
}

/* Before rig_open there is no stream state: the accessor serves the raw
 * backend declaration (native semantics, native_* fields zero). */
void test_caps_pre_open_raw(void)
{
    rig_register(&stub_caps_with_stream);
    RIG *rig = rig_init(stub_caps_with_stream.rig_model);
    TEST_ASSERT(rig != NULL);

    const struct rig_stream_caps *audio = rig_stream_caps_at(rig, 0);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->formats == (RIG_STREAM_FORMAT_PCM_S16
                                  | RIG_STREAM_FORMAT_PCM_F32));
    TEST_CHECK(audio->native_formats == 0);

    rig_cleanup(rig);
}

/* A fully native open (format, rate and channels all declared) reports
 * RIG_STREAM_CONV_NONE and satisfies require_native. */
void test_conversions_getter(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    TEST_CHECK(rig_stream_get_conversions(NULL) == -RIG_EINVAL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->require_native = RIG_STREAM_CONV_ALL;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    TEST_CHECK(rig_stream_get_conversions(stream) == RIG_STREAM_CONV_NONE);

    rig_stream_close(rig, stream);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

/* The channel map is a stage like the others: against a mono-only backend
 * a stereo request is refused when CHANNELS is required native, and served
 * when the demand names a different stage. */
void test_require_native_channels_stage(void)
{
    RIG *rig = setup_rig(&stub_caps_mono_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->sample_rate = 48000;
    cfg->channels = 2;                  /* mono backend -> upmix */

    rig_stream_t *stream = NULL;
    cfg->require_native = RIG_STREAM_CONV_CHANNELS;
    int ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == -RIG_ENAVAIL && stream == NULL);
    TEST_MSG("channels demand on an upmixed open: got %d, expected %d",
             ret, -RIG_ENAVAIL);

    cfg->require_native = RIG_STREAM_CONV_FORMAT | RIG_STREAM_CONV_RATE;
    stream = NULL;
    ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("format+rate demand on an upmixed open returned %d", ret);

    if (ret == RIG_OK)
    {
        TEST_CHECK(rig_stream_get_conversions(stream)
                   == RIG_STREAM_CONV_CHANNELS);
        rig_stream_close(rig, stream);
    }

    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

/* rig_stream_config_alloc returns a zeroed, library-sized config; the app
 * fills fields, opens with it, then frees it (the stream keeps its own copy).
 * rig_stream_config_free(NULL) is a no-op. */
void test_config_alloc_free(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);

    /* Zeroed on alloc: 0 == default everywhere */
    TEST_CHECK(cfg->type == 0);
    TEST_CHECK(cfg->format == 0);
    TEST_CHECK(cfg->sample_rate == 0);
    TEST_CHECK(cfg->channels == 0);

    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, cfg, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_ASSERT(stream != NULL);

    rig_stream_close(rig, stream);

    /* Freeing the config after open is safe: the stream copied it. */
    rig_stream_config_free(cfg);
    /* free(NULL) is a no-op */
    rig_stream_config_free(NULL);

    teardown_rig(rig);
}

/* rig_stream_get_max_payload reports the effective, frame-aligned payload
 * derived from config.mtu: default (0) gives the 1500-derived value, and a
 * huge MTU clamps to the jumbo ceiling. NULL stream returns -1. */
void test_get_max_payload(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;   /* frame_bytes = 2 */
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    /* Default MTU: 1500 - 40 - 8 - 32 = 1420, already 2-aligned. */
    rig_stream_t *s = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &s) == RIG_OK);
    TEST_CHECK(rig_stream_get_max_payload(s) == 1420);
    TEST_MSG("default max_payload = %d", rig_stream_get_max_payload(s));
    rig_stream_close(rig, s);

    /* Huge MTU clamps to the jumbo ceiling: 9216 - 80 = 9136, 2-aligned. */
    cfg->mtu = 100000;
    s = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &s) == RIG_OK);
    TEST_CHECK(rig_stream_get_max_payload(s) == 9136);
    TEST_MSG("clamped max_payload = %d", rig_stream_get_max_payload(s));
    rig_stream_close(rig, s);

    rig_stream_config_free(cfg);

    TEST_CHECK(rig_stream_get_max_payload(NULL) == -1);

    teardown_rig(rig);
}

/* open must reject a NULL config with EINVAL rather than dereferencing it. */
void test_open_null_config(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *stream = NULL;
    TEST_CHECK(rig_stream_open(rig, NULL, &stream) == -RIG_EINVAL);

    teardown_rig(rig);
}

void test_open_close(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("rig_stream_open returned %d", ret);
    TEST_CHECK(stream != NULL);

    ret = rig_stream_close(rig, stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("rig_stream_close returned %d", ret);

    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_default_buffer_derived_from_rate(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    /* No buffer_bytes / buffer_duration_ms: audio defaults to 250 ms at the
     * configured rate and format (48k S16 mono = 24000 B, ring rounds up to
     * the next power of 2). */
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_CHECK(stream->ringbuf.capacity == 32768);
    TEST_MSG("capacity=%zu", stream->ringbuf.capacity);
    rig_stream_close(rig, stream);

    /* An explicit buffer_duration_ms still wins (100 ms = 9600 B -> 16384). */
    config->buffer_duration_ms = 100;
    stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_CHECK(stream->ringbuf.capacity == 16384);
    TEST_MSG("capacity=%zu", stream->ringbuf.capacity);
    rig_stream_close(rig, stream);

    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_open_unsupported_format(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_OPUS;  /* Not in stub caps */
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("Expected -RIG_EINVAL, got %d", ret);

    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_open_unsupported_rate(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 96000;  /* Not in stub caps */
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("Expected -RIG_EINVAL, got %d", ret);

    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_open_no_backend(void)
{
    RIG *rig = setup_rig(&stub_caps_no_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_CHECK(ret == -RIG_ENIMPL);
    teardown_rig(rig);

    rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_caps *original = rig->caps;
    struct rig_caps caps = *original;
    rig->caps = &caps;
    stub_stream_open_calls = 0;
    caps.stream_close = NULL;
    TEST_CHECK(rig_stream_open(rig, config, &stream) == -RIG_ENIMPL);
    TEST_CHECK(stub_stream_open_calls == 0);
    caps.stream_close = stub_stream_close;
    caps.stream_open = NULL;
    TEST_CHECK(rig_stream_open(rig, config, &stream) == -RIG_ENIMPL);
    TEST_CHECK(stream == NULL);
    rig->caps = original;

    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_close_null(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    int ret = rig_stream_close(rig, NULL);
    TEST_CHECK(ret == -RIG_EINVAL);

    teardown_rig(rig);
}

/* read/write must reject NULL rig/stream/buffer/count pointers with EINVAL
 * rather than dereferencing them. */
void test_read_write_null_args(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);

    unsigned char buf[16];
    size_t n = 0;

    TEST_CHECK(rig_stream_read(rig, NULL, buf, sizeof(buf), &n, 10, NULL)
               == -RIG_EINVAL);
    TEST_CHECK(rig_stream_read(rig, stream, NULL, sizeof(buf), &n, 10, NULL)
               == -RIG_EINVAL);
    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), NULL, 10, NULL)
               == -RIG_EINVAL);

    TEST_CHECK(rig_stream_write(rig, NULL, buf, sizeof(buf), &n, 10, NULL)
               == -RIG_EINVAL);
    TEST_CHECK(rig_stream_write(rig, stream, NULL, sizeof(buf), &n, 10, NULL)
               == -RIG_EINVAL);
    TEST_CHECK(rig_stream_write(rig, stream, buf, sizeof(buf), NULL, 10, NULL)
               == -RIG_EINVAL);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_read_write_ringbuf(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_ASSERT(ret == RIG_OK);

    /* Write directly to ring buffer (simulating backend producer) */
    int16_t samples[4] = { 100, -200, 32767, -32768 };
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));

    /* Read via API */
    int16_t out[4] = { 0 };
    size_t bytes_read = 0;
    ret = rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 100, NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(bytes_read == sizeof(samples));
    TEST_CHECK(memcmp(samples, out, sizeof(samples)) == 0);
    TEST_MSG("bytes_read=%zu", bytes_read);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_overrun_underrun_counters(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    config->buffer_bytes = 64;  /* Small buffer for easy overrun */
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_ASSERT(ret == RIG_OK);

    struct rig_stream_stats stats;
    TEST_CHECK(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK(stats.overruns == 0);
    TEST_CHECK(stats.underruns == 0);

    /* Cause overrun: fill buffer, then write more to overflow */
    uint8_t data[64];
    memset(data, 0xAA, sizeof(data));
    stream_ringbuf_write(&stream->ringbuf, data,
                         sizeof(data));  /* Fill to capacity */
    stream_ringbuf_write(&stream->ringbuf, data,
                         1);             /* Overflows by 1 byte */
    rig_stream_get_stats(rig, stream, &stats);
    TEST_CHECK(stats.overruns == 1);

    /* Cause underrun: read from empty buffer with short timeout */
    uint8_t out[8];
    uint8_t drain[64];
    size_t bytes_read = 0;
    /* Drain first */
    stream_ringbuf_read(&stream->ringbuf, drain, sizeof(drain), 10);
    /* Now read from empty */
    ret = rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 10, NULL);
    TEST_CHECK(ret == -RIG_ETIMEOUT);
    rig_stream_get_stats(rig, stream, &stats);
    TEST_CHECK(stats.underruns >= 1);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_gap_counter(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    config->buffer_bytes = 256;
    rig_stream_t *stream = NULL;
    struct rig_stream_stats stats;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_ASSERT(ret == RIG_OK);

    /* Initially zero */
    TEST_CHECK(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK(stats.gaps == 0);

    /* Backend reports radio-side gaps */
    rig_stream_mark_gap(stream, 100);
    rig_stream_get_stats(rig, stream, &stats);
    TEST_CHECK(stats.gaps == 1);
    TEST_CHECK(stats.dropped_samples_gap == 100);

    rig_stream_mark_gap(stream, 0);
    rig_stream_get_stats(rig, stream, &stats);
    TEST_CHECK(stats.gaps == 2);
    TEST_CHECK(stats.gaps_unknown == 1);

    /* NULL checks */
    TEST_CHECK(rig_stream_get_stats(NULL, stream, &stats) == -RIG_EINVAL);
    TEST_CHECK(rig_stream_get_stats(rig, NULL, &stats) == -RIG_EINVAL);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_get_type_id(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    TEST_CHECK(rig_stream_get_type(stream) == RIG_STREAM_TYPE_AUDIO_RX);
    TEST_CHECK(rig_stream_get_id(stream) == 0);  /* First stream, id=0 */

    /* Open a second stream, verify id increments */
    rig_stream_t *stream2 = NULL;
    rig_stream_open(rig, config, &stream2);
    TEST_ASSERT(stream2 != NULL);
    TEST_CHECK(rig_stream_get_id(stream2) == 1);

    rig_stream_close(rig, stream);
    rig_stream_close(rig, stream2);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_per_type_namespace(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *audio_config = rig_stream_config_alloc();
    TEST_ASSERT(audio_config != NULL);
    audio_config->type = RIG_STREAM_TYPE_AUDIO_RX;
    audio_config->format = RIG_STREAM_FORMAT_PCM_S16;
    audio_config->sample_rate = 48000;
    audio_config->channels = 1;
    struct rig_stream_config *iq_config = rig_stream_config_alloc();
    TEST_ASSERT(iq_config != NULL);
    iq_config->type = RIG_STREAM_TYPE_IQ_RX;
    iq_config->format = RIG_STREAM_FORMAT_IQ_CS16;
    iq_config->sample_rate = 48000;
    iq_config->channels = 1;

    rig_stream_t *audio_stream = NULL;
    rig_stream_t *iq_stream = NULL;

    int ret1 = rig_stream_open(rig, audio_config, &audio_stream);
    int ret2 = rig_stream_open(rig, iq_config, &iq_stream);

    TEST_CHECK(ret1 == RIG_OK);
    TEST_CHECK(ret2 == RIG_OK);

    /* Both should have id=0 since they're different types */
    TEST_CHECK(rig_stream_get_id(audio_stream) == 0);
    TEST_CHECK(rig_stream_get_id(iq_stream) == 0);
    TEST_CHECK(rig_stream_get_type(audio_stream) == RIG_STREAM_TYPE_AUDIO_RX);
    TEST_CHECK(rig_stream_get_type(iq_stream) == RIG_STREAM_TYPE_IQ_RX);

    rig_stream_close(rig, audio_stream);
    rig_stream_close(rig, iq_stream);
    rig_stream_config_free(iq_config);
    rig_stream_config_free(audio_config);
    teardown_rig(rig);
}

void test_pause_resume(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    TEST_CHECK(stream->paused == 0);

    /* Write data so there's something to read */
    int16_t samples[4] = { 100, -200, 32767, -32768 };
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));

    /* Pause the stream */
    int ret = rig_stream_pause(rig, stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stream->paused == 1);

    /* Read while paused should return -RIG_ETIMEOUT (data not delivered) */
    int16_t out[4] = { 0 };
    size_t bytes_read = 0;
    ret = rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 10, NULL);
    TEST_CHECK(ret == -RIG_ETIMEOUT);
    TEST_MSG("Expected -RIG_ETIMEOUT while paused, got %d", ret);
    TEST_CHECK(bytes_read == 0);

    /* Resume */
    ret = rig_stream_resume(rig, stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stream->paused == 0);

    /* Now read should succeed and return the original data */
    ret = rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 100, NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(bytes_read == sizeof(samples));
    TEST_CHECK(memcmp(samples, out, sizeof(samples)) == 0);
    TEST_MSG("Data after resume should match original");

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

struct pause_wake_ctx
{
    RIG *rig;
    rig_stream_t *stream;
    int timeout_ms;
    int read_ret;
    size_t bytes_read;
    pthread_mutex_t done_lock;
    pthread_cond_t done_cond;
    int done;
};

static void *pause_wake_reader(void *arg)
{
    struct pause_wake_ctx *c = arg;
    unsigned char buf[64];

    c->read_ret = rig_stream_read(c->rig, c->stream, buf, sizeof(buf),
                                  &c->bytes_read, c->timeout_ms, NULL);

    pthread_mutex_lock(&c->done_lock);
    c->done = 1;
    pthread_cond_signal(&c->done_cond);
    pthread_mutex_unlock(&c->done_lock);
    return NULL;
}

static int wait_for_blocked_reader(rig_stream_t *stream, long watchdog_ms)
{
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (;;)
    {
        int blocked;
        long elapsed_ms;

        pthread_mutex_lock(&stream->ringbuf.lock);
        blocked = stream->blocked_waiters;
        pthread_mutex_unlock(&stream->ringbuf.lock);

        if (blocked > 0)
        {
            return 1;
        }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000
                     + (t1.tv_nsec - t0.tv_nsec) / 1000000;

        if (elapsed_ms >= watchdog_ms)
        {
            return 0;
        }

        sched_yield();
    }
}

static int wait_for_reader_done(struct pause_wake_ctx *c, long watchdog_ms)
{
    struct timespec ts;
    int completed;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += watchdog_ms / 1000;
    ts.tv_nsec += (watchdog_ms % 1000) * 1000000L;

    if (ts.tv_nsec >= 1000000000L)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&c->done_lock);

    while (!c->done)
    {
        if (pthread_cond_timedwait(&c->done_cond, &c->done_lock, &ts)
                == ETIMEDOUT)
        {
            break;
        }
    }

    completed = c->done;
    pthread_mutex_unlock(&c->done_lock);
    return completed;
}

/* An indefinite rig_stream_read() already blocked on an empty ring must wake
 * promptly when rig_stream_pause() is called, report -RIG_ETIMEOUT without
 * booking an underrun, and preserve data queued before rig_stream_resume(). */
void test_pause_wakes_indefinite_reader(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    rig_stream_config_free(config);

    /* Produce and drain once so write_total > 0 and timeouts would underrun. */
    int16_t seed[4] = { 10, 20, 30, 40 };
    int16_t out[4] = { 0 };
    size_t got = 0;
    stream_ringbuf_write(&stream->ringbuf, seed, sizeof(seed));
    TEST_ASSERT(rig_stream_read(rig, stream, out, sizeof(out), &got, 100,
                                NULL) == RIG_OK);
    TEST_ASSERT(got == sizeof(seed));

    struct pause_wake_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rig = rig;
    ctx.stream = stream;
    ctx.timeout_ms = -1;
    ctx.read_ret = 999;
    ctx.bytes_read = 999;
    TEST_ASSERT(pthread_mutex_init(&ctx.done_lock, NULL) == 0);
    TEST_ASSERT(pthread_cond_init(&ctx.done_cond, NULL) == 0);

    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, pause_wake_reader, &ctx) == 0);
    TEST_ASSERT(wait_for_blocked_reader(stream, 3000));

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);

    int completed = wait_for_reader_done(&ctx, 3000);

    if (!completed)
    {
        /* Unblock the stuck reader so the test cleans up instead of hanging. */
        rig_stream_close(rig, stream);
        stream = NULL;
    }

    pthread_join(th, NULL);
    pthread_cond_destroy(&ctx.done_cond);
    pthread_mutex_destroy(&ctx.done_lock);

    TEST_CHECK_(completed, "indefinite reader did not wake on rig_stream_pause");
    TEST_CHECK_(ctx.read_ret == -RIG_ETIMEOUT, "read returned %d", ctx.read_ret);
    TEST_CHECK(ctx.bytes_read == 0);

    if (stream != NULL)
    {
        struct rig_stream_stats st;
        TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
        TEST_CHECK_(st.underruns == 0, "underruns=%u", st.underruns);

        /* Data buffered while paused stays intact until resume. */
        int16_t queued[4] = { 111, -222, 333, -444 };
        stream_ringbuf_write(&stream->ringbuf, queued, sizeof(queued));
        TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 100,
                                   NULL) == -RIG_ETIMEOUT);
        TEST_CHECK(got == 0);
        TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
        TEST_CHECK_(st.underruns == 0, "underruns=%u", st.underruns);

        TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
        TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 100,
                                   NULL) == RIG_OK);
        TEST_CHECK(got == sizeof(queued));
        TEST_CHECK(memcmp(out, queued, sizeof(queued)) == 0);

        rig_stream_close(rig, stream);
    }

    teardown_rig(rig);
}

/* A finite-timeout rig_stream_read() already waiting on an empty ring must
 * wake on rig_stream_pause() before its deadline and must not book an
 * underrun; after resume, genuine starvation still increments underruns. */
void test_pause_wakes_timed_reader_without_underrun(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    rig_stream_config_free(config);

    int16_t seed[4] = { 1, 2, 3, 4 };
    int16_t out[4] = { 0 };
    size_t got = 0;
    stream_ringbuf_write(&stream->ringbuf, seed, sizeof(seed));
    TEST_ASSERT(rig_stream_read(rig, stream, out, sizeof(out), &got, 100,
                                NULL) == RIG_OK);

    struct pause_wake_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rig = rig;
    ctx.stream = stream;
    ctx.timeout_ms = 6000;
    ctx.read_ret = 999;
    ctx.bytes_read = 999;
    TEST_ASSERT(pthread_mutex_init(&ctx.done_lock, NULL) == 0);
    TEST_ASSERT(pthread_cond_init(&ctx.done_cond, NULL) == 0);

    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, pause_wake_reader, &ctx) == 0);
    TEST_ASSERT(wait_for_blocked_reader(stream, 3000));

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);

    int completed = wait_for_reader_done(&ctx, 2000);

    if (!completed)
    {
        rig_stream_close(rig, stream);
        stream = NULL;
    }

    pthread_join(th, NULL);
    pthread_cond_destroy(&ctx.done_cond);
    pthread_mutex_destroy(&ctx.done_lock);

    TEST_CHECK_(completed,
                "timed reader did not wake on rig_stream_pause before watchdog");
    TEST_CHECK_(ctx.read_ret == -RIG_ETIMEOUT, "read returned %d", ctx.read_ret);
    TEST_CHECK(ctx.bytes_read == 0);

    if (stream != NULL)
    {
        struct rig_stream_stats st;
        TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
        TEST_CHECK_(st.underruns == 0, "underruns=%u", st.underruns);

        TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
        TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 20,
                                   NULL) == -RIG_ETIMEOUT);
        TEST_CHECK(got == 0);
        TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
        TEST_CHECK_(st.underruns == 1, "expected 1 underrun after resume, got %u",
                    st.underruns);

        rig_stream_close(rig, stream);
    }

    teardown_rig(rig);
}

/* Pause preserves already-buffered data across a failure until resume drains
 * it, while a paused empty stream that fails reports -RIG_EIO without booking
 * an underrun. */
void test_pause_with_buffered_data_and_failure(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    rig_stream_config_free(config);

    int16_t samples[4] = { 12, -34, 56, -78 };
    int16_t out[4] = { 0 };
    size_t got = 0;
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    stream_mark_failed(stream, RIG_COMM_REASON_PEER_DISCONNECT);

    /* Buffered data stays withheld while paused. */
    TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 50,
                               NULL) == -RIG_ETIMEOUT);
    TEST_CHECK(got == 0);

    /* Resume delivers buffered data, then reports the failure. */
    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 100,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(samples));
    TEST_CHECK(memcmp(out, samples, sizeof(samples)) == 0);

    /* Pausing an already-empty failed stream still surfaces -RIG_EIO. */
    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &got, 50,
                               NULL) == -RIG_EIO);
    TEST_CHECK(got == 0);

    struct rig_stream_stats st;
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.underruns == 0, "underruns=%u", st.underruns);

    rig_stream_close(rig, stream);
    teardown_rig(rig);
}

struct tx_pause_wait_ctx
{
    struct rig_stream_ringbuf *rb;
    int wait_ret;
    size_t got;
    float buf[4];
    pthread_mutex_t sync_lock;
    pthread_cond_t sync_cond;
    int entered;
    int done;
};

static void *tx_pause_ringbuf_waiter(void *arg)
{
    struct tx_pause_wait_ctx *c = arg;

    pthread_mutex_lock(&c->rb->lock);
    pthread_mutex_lock(&c->sync_lock);
    c->entered = 1;
    pthread_cond_signal(&c->sync_cond);
    pthread_mutex_unlock(&c->sync_lock);

    c->wait_ret = stream_ringbuf_wait_data_locked(c->rb, -1);

    if (c->wait_ret == 0)
    {
        c->got = stream_ringbuf_consume_locked(c->rb,
                                               (unsigned char *)c->buf,
                                               sizeof(c->buf));
    }

    pthread_mutex_unlock(&c->rb->lock);

    pthread_mutex_lock(&c->sync_lock);
    c->done = 1;
    pthread_cond_signal(&c->sync_cond);
    pthread_mutex_unlock(&c->sync_lock);

    return NULL;
}

/* Pausing a TX stream sets stream->paused for backend workers that check it,
 * but must leave ringbuf.paused clear so TX workers blocked in
 * stream_ringbuf_wait_data_locked() (such as Icom LAN TX) do not spin or
 * treat pause as a mid-frame underrun. */
void test_pause_tx_keeps_ringbuf_unpaused(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_TX;
    config->format = RIG_STREAM_FORMAT_PCM_F32;
    config->sample_rate = 2056000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    TEST_ASSERT(stream != NULL);
    rig_stream_config_free(config);

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);

    pthread_mutex_lock(&stream->ringbuf.lock);
    TEST_CHECK(stream->paused == 1);
    TEST_CHECK(stream->ringbuf.paused == 0);
    pthread_mutex_unlock(&stream->ringbuf.lock);

    struct tx_pause_wait_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rb = &stream->ringbuf;
    ctx.wait_ret = 999;
    TEST_ASSERT(pthread_mutex_init(&ctx.sync_lock, NULL) == 0);
    TEST_ASSERT(pthread_cond_init(&ctx.sync_cond, NULL) == 0);

    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, tx_pause_ringbuf_waiter, &ctx) == 0);

    /* Wait until the waiter has acquired rb->lock, then acquire rb->lock so
     * it has either parked inside pthread_cond_wait() or returned early. */
    pthread_mutex_lock(&ctx.sync_lock);

    while (!ctx.entered)
    {
        pthread_cond_wait(&ctx.sync_cond, &ctx.sync_lock);
    }

    pthread_mutex_unlock(&ctx.sync_lock);

    pthread_mutex_lock(&stream->ringbuf.lock);
    pthread_mutex_unlock(&stream->ringbuf.lock);

    float samples[4] = { 0.25f, -0.5f, 0.75f, -1.0f };
    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, stream, samples, sizeof(samples),
                                &written, 100, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(samples));

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;

    pthread_mutex_lock(&ctx.sync_lock);

    while (!ctx.done)
    {
        if (pthread_cond_timedwait(&ctx.sync_cond, &ctx.sync_lock, &ts)
                == ETIMEDOUT)
        {
            break;
        }
    }

    int completed = ctx.done;
    pthread_mutex_unlock(&ctx.sync_lock);

    if (!completed)
    {
        rig_stream_close(rig, stream);
        stream = NULL;
    }

    pthread_join(th, NULL);
    pthread_cond_destroy(&ctx.sync_cond);
    pthread_mutex_destroy(&ctx.sync_lock);

    TEST_CHECK_(completed, "TX ringbuf waiter did not complete on write");
    TEST_CHECK_(ctx.wait_ret == 0,
                "TX ringbuf wait returned %d while paused", ctx.wait_ret);
    TEST_CHECK(ctx.got == sizeof(samples));
    TEST_CHECK(memcmp(ctx.buf, samples, sizeof(samples)) == 0);

    if (stream != NULL)
    {
        TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
        pthread_mutex_lock(&stream->ringbuf.lock);
        TEST_CHECK(stream->paused == 0);
        TEST_CHECK(stream->ringbuf.paused == 0);
        pthread_mutex_unlock(&stream->ringbuf.lock);
        rig_stream_close(rig, stream);
    }

    teardown_rig(rig);
}

static int read_muted_fixture(RIG *rig, rig_stream_t *stream, void *buffer,
                              size_t size, size_t *read_bytes, int timeout_ms,
                              struct rig_stream_read_info *info)
{
    (void)rig;
    (void)info;
    *read_bytes = stream_ringbuf_read(&stream->ringbuf, buffer, size, timeout_ms);
    return RIG_OK;
}

static void test_mute_sample_formats(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_caps *original = rig->caps;
    struct rig_caps caps = *original;
    rig->caps = &caps;
    const rig_stream_format_t formats[] =
    {
        RIG_STREAM_FORMAT_PCM_U8, RIG_STREAM_FORMAT_IQ_CU8,
        RIG_STREAM_FORMAT_PCM_F32
    };

    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
    {
        struct rig_stream_config cfg = { 0 };
        cfg.struct_size = sizeof(cfg);
        cfg.type = formats[i] == RIG_STREAM_FORMAT_IQ_CU8
                   ? RIG_STREAM_TYPE_IQ_RX : RIG_STREAM_TYPE_AUDIO_RX;
        cfg.format = formats[i];
        cfg.sample_rate = 48000;
        cfg.channels = 1;
        unsigned char silence = cfg.format == RIG_STREAM_FORMAT_PCM_F32
                                ? 0 : 0x80;

        for (int custom = 0; custom <= 1; ++custom)
        {
            TEST_CASE_("format %u, custom %d", cfg.format, custom);
            caps.stream_read = custom ? read_muted_fixture : NULL;
            rig_stream_t *rx = NULL;
            TEST_ASSERT(rig_stream_open(rig, &cfg, &rx) == RIG_OK);
            unsigned char input[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            unsigned char output[4];
            size_t n;
            stream_ringbuf_write(&rx->ringbuf, input, sizeof(input));
            TEST_ASSERT(rig_stream_mute(rig, rx) == RIG_OK);
            TEST_ASSERT(rig_stream_read(rig, rx, output, sizeof(output),
                                        &n, 0, NULL) == RIG_OK);
            TEST_ASSERT(n == sizeof(output));

            for (size_t j = 0; j < n; ++j)
            {
                TEST_CHECK(output[j] == silence);
            }

            TEST_ASSERT(rig_stream_unmute(rig, rx) == RIG_OK);
            TEST_ASSERT(rig_stream_read(rig, rx, output, sizeof(output),
                                        &n, 0, NULL) == RIG_OK);
            TEST_CHECK(n == sizeof(output) && !memcmp(output, input + 4, n));
            TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        }
    }

    rig->caps = original;
    teardown_rig(rig);
}

void test_mute_unmute(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    TEST_CHECK(stream->muted == 0);

    /* Write nonzero data */
    int16_t samples[4] = { 100, -200, 32767, -32768 };
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));

    /* Mute the stream */
    int ret = rig_stream_mute(rig, stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stream->muted == 1);

    /* Read while muted: should return zeros (silence), not the real data */
    int16_t out[4] = { 99, 99, 99, 99 };
    size_t bytes_read = 0;
    ret = rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 100, NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(bytes_read == sizeof(samples));

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(out[i] == 0);
        TEST_MSG("out[%d] = %d (expected 0 while muted)", i, out[i]);
    }

    /* Data should be consumed from ring buffer even when muted */
    TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == 0);

    /* Unmute */
    ret = rig_stream_unmute(rig, stream);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stream->muted == 0);

    /* Write new data and read — should get real data now */
    int16_t samples2[2] = { 500, -500 };
    stream_ringbuf_write(&stream->ringbuf, samples2, sizeof(samples2));
    ret = rig_stream_read(rig, stream, out, sizeof(samples2), &bytes_read, 100,
                          NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(bytes_read == sizeof(samples2));
    TEST_CHECK(out[0] == 500 && out[1] == -500);
    TEST_MSG("After unmute: out[0]=%d out[1]=%d", out[0], out[1]);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_set_buffer_size(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    config->buffer_bytes = 4096;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_ASSERT(ret == RIG_OK);

    /* Ring buffer capacity should be >= requested (power of 2) */
    TEST_CHECK(stream->ringbuf.capacity >= 4096);
    TEST_MSG("capacity=%zu", stream->ringbuf.capacity);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_max_streams_enforced(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    rig_stream_t *s1 = NULL;
    rig_stream_t *s2 = NULL;
    rig_stream_t *s3 = NULL;

    TEST_CHECK(rig_stream_open(rig, cfg, &s1) == RIG_OK);
    TEST_CHECK(rig_stream_open(rig, cfg, &s2) == RIG_OK);
    TEST_CHECK(rig_stream_open(rig, cfg, &s3) == -RIG_EINVAL);
    TEST_MSG("third AUDIO_RX open should fail (max_streams=2)");

    rig_stream_close(rig, s1);
    rig_stream_close(rig, s2);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}


void test_buffer_duration_ms(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    config->buffer_bytes = 0;
    config->buffer_duration_ms = 100;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);

    TEST_CHECK(ret == RIG_OK);
    TEST_ASSERT(stream != NULL);
    /* 48000 * 2 * 0.1 = 9600 bytes requested; ring rounds up to power of 2 */
    TEST_CHECK(stream->ringbuf.capacity >= 9600);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}


void test_mute_while_paused(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;

    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    int16_t samples[4] = { 100, -200, 300, -400 };
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    TEST_CHECK(rig_stream_mute(rig, stream) == RIG_OK);

    int16_t out[4] = { 0 };
    size_t br = 0;
    int ret = rig_stream_read(rig, stream, out, sizeof(out), &br, 10, NULL);

    TEST_CHECK(ret == -RIG_ETIMEOUT);
    TEST_CHECK(br == 0);

    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);

    ret = rig_stream_read(rig, stream, out, sizeof(out), &br, 100, NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(br == sizeof(samples));

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(out[i] == 0);
    }

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}


void test_default_buffer_size(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    /* Audio stream with buffer_bytes=0 defaults to 250 ms at the configured
     * rate/format (48k S16 mono = 24000 B, rounded up to a power of 2) */
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    config->buffer_bytes = 0;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);
    TEST_CHECK(stream->ringbuf.capacity == 32768);
    TEST_MSG("audio capacity=%zu", stream->ringbuf.capacity);
    rig_stream_close(rig, stream);

    /* I/Q stream with buffer_bytes=0 should get default IQ ring size */
    struct rig_stream_config *iq_config = rig_stream_config_alloc();
    TEST_ASSERT(iq_config != NULL);
    iq_config->type = RIG_STREAM_TYPE_IQ_RX;
    iq_config->format = RIG_STREAM_FORMAT_IQ_CS16;
    iq_config->sample_rate = 48000;
    iq_config->channels = 1;
    iq_config->buffer_bytes = 0;
    rig_stream_t *iq_stream = NULL;
    rig_stream_open(rig, iq_config, &iq_stream);
    TEST_ASSERT(iq_stream != NULL);
    TEST_CHECK(iq_stream->ringbuf.capacity == 4 * 1024 * 1024);
    TEST_MSG("iq capacity=%zu", iq_stream->ringbuf.capacity);
    rig_stream_close(rig, iq_stream);

    rig_stream_config_free(iq_config);
    rig_stream_config_free(config);
    teardown_rig(rig);
}


/* ------------------------------------------------------------------ */
/* Metadata tests                                                      */
/* ------------------------------------------------------------------ */

void test_get_latest_metadata(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    /* Set a known frequency in cache */
    rig_set_cache_freq(rig, RIG_VFO_A, 14074000);
    rig_set_cache_ptt(rig, RIG_PTT_OFF);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    struct rig_stream_metadata meta;
    int ret = rig_stream_read_metadata(rig, stream, &meta);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(meta.vfo_freq == 14074000);
    TEST_CHECK(meta.ptt == 0);
    TEST_CHECK(meta.field_mask & RIG_STREAM_META_VFO_FREQ);
    TEST_CHECK(meta.field_mask & RIG_STREAM_META_PTT);
    TEST_CHECK(meta.field_mask & RIG_STREAM_META_VFO_ID);
    TEST_MSG("freq=%llu ptt=%d mask=0x%x",
             (unsigned long long)meta.vfo_freq, meta.ptt, meta.field_mask);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_write_metadata(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_caps session = stub_stream_caps[0];
    session.type = RIG_STREAM_TYPE_AUDIO_TX;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_TX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    /* Write metadata with a frequency change */
    struct rig_stream_metadata meta =
    {
        .field_mask = RIG_STREAM_META_VFO_FREQ,
        .sample_index = 1000,
        .vfo_freq = 14200000,
        .ptt = 0,
        .vfo_id = 0,
    };
    stub_set_freq_calls = 0;
    stub_set_freq_last = 0;

    int ret = rig_stream_write_metadata(rig, stream, &meta);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("write_metadata returned %d", ret);

    /* First write applies the frequency exactly once. */
    TEST_CHECK(stub_set_freq_calls == 1);
    TEST_CHECK(stub_set_freq_last == 14200000);
    TEST_CHECK(stream->last_metadata.vfo_freq == 14200000);
    TEST_MSG("last_metadata.vfo_freq = %llu",
             (unsigned long long)stream->last_metadata.vfo_freq);

    /* Writing the same frequency is suppressed by change detection: no
     * additional rig_set_freq call. */
    ret = rig_stream_write_metadata(rig, stream, &meta);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stub_set_freq_calls == 1);

    /* A different frequency applies once more and updates last_metadata. */
    meta.vfo_freq = 14250000;
    ret = rig_stream_write_metadata(rig, stream, &meta);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(stub_set_freq_calls == 2);
    TEST_CHECK(stub_set_freq_last == 14250000);
    TEST_CHECK(stream->last_metadata.vfo_freq == 14250000);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

void test_metadata_changed(void)
{
    struct rig_stream_metadata a =
    {
        .field_mask = RIG_STREAM_META_VFO_FREQ | RIG_STREAM_META_PTT,
        .sample_index = 100,
        .vfo_freq = 14074000,
        .ptt = 0,
        .vfo_id = 0,
    };
    struct rig_stream_metadata b = a;

    /* Identical (ignoring sample_index) -> 0 */
    b.sample_index = 200;
    TEST_CHECK(stream_metadata_changed(&a, &b) == 0);
    TEST_MSG("Identical metadata should return 0");

    /* Change freq -> 1 */
    b.vfo_freq = 14075000;
    TEST_CHECK(stream_metadata_changed(&a, &b) == 1);
    TEST_MSG("Different freq should return 1");

    /* Restore freq, change PTT -> 1 */
    b.vfo_freq = a.vfo_freq;
    b.ptt = 1;
    TEST_CHECK(stream_metadata_changed(&a, &b) == 1);
    TEST_MSG("Different ptt should return 1");

    /* Change only sample_index -> 0 */
    b = a;
    b.sample_index = 999;
    TEST_CHECK(stream_metadata_changed(&a, &b) == 0);
    TEST_MSG("Only sample_index differs should return 0");
}

void test_metadata_field_mask(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    /* Set freq to 0 — should still have FREQ bit set */
    rig_set_cache_freq(rig, RIG_VFO_A, 0);
    rig_set_cache_ptt(rig, RIG_PTT_OFF);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    struct rig_stream_metadata meta;
    rig_stream_read_metadata(rig, stream, &meta);

    /* All three fields should always be present */
    TEST_CHECK((meta.field_mask & RIG_STREAM_META_VFO_FREQ) != 0);
    TEST_CHECK((meta.field_mask & RIG_STREAM_META_PTT) != 0);
    TEST_CHECK((meta.field_mask & RIG_STREAM_META_VFO_ID) != 0);
    TEST_CHECK(meta.vfo_freq == 0);
    TEST_CHECK(meta.ptt == 0);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}


void test_write_via_api(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_caps session = stub_stream_caps[0];
    session.type = RIG_STREAM_TYPE_AUDIO_TX;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_TX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);
    int16_t samples[4] = { 111, -222, 333, -444 };
    size_t bytes_written = 0;
    int ret = rig_stream_write(rig, stream, samples, sizeof(samples),
                               &bytes_written, 0, NULL);
    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(bytes_written == sizeof(samples));
    TEST_MSG("bytes_written=%zu", bytes_written);

    int16_t out[4] = { 0 };
    size_t bytes_read = 99;
    TEST_CHECK(rig_stream_read(rig, stream, out, sizeof(out), &bytes_read, 0,
                               NULL) == -RIG_EINVAL);
    TEST_CHECK(bytes_read == 0);
    struct rig_stream_metadata meta;
    TEST_CHECK(rig_stream_read_metadata(rig, stream, &meta) == -RIG_EINVAL);
    TEST_ASSERT(stream_ringbuf_read(&stream->ringbuf, out, sizeof(out), 0)
                == sizeof(out));
    TEST_CHECK(memcmp(samples, out, sizeof(samples)) == 0);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

static void test_pcm_write_backpressure(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.formats = RIG_STREAM_FORMAT_PCM_S16;
    session.sample_rates[0] = 48000;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    int16_t input[64], out[32];

    for (int i = 0; i < 64; ++i) { input[i] = (int16_t)i; }

    size_t n = 999;
    TEST_CHECK(rig_stream_write(rig, stream, input, sizeof(input), &n, 0,
                                NULL) == RIG_OK);
    TEST_CHECK(n == sizeof(out));
    TEST_CHECK(rig_stream_write(rig, stream, input + 32, sizeof(out), &n, 5,
                                NULL) == -RIG_ETIMEOUT);
    TEST_CHECK(n == 0);
    TEST_CHECK(stream_ringbuf_read(&stream->ringbuf, out, sizeof(out),
                                   0) == sizeof(out));
    TEST_CHECK(memcmp(out, input, sizeof(out)) == 0);
    TEST_CHECK(rig_stream_write(rig, stream, input + 32, sizeof(out), &n, 0,
                                NULL) == RIG_OK);
    TEST_CHECK(n == sizeof(out));
    TEST_CHECK(stream_ringbuf_read(&stream->ringbuf, out, sizeof(out),
                                   0) == sizeof(out));
    TEST_CHECK(memcmp(out, input + 32, sizeof(out)) == 0);
    TEST_CHECK(stream->ringbuf.overrun_count == 0);
    TEST_CHECK(rig_stream_write(rig, stream, input, 3, &n, 0, NULL) == -RIG_EINVAL);
    TEST_CHECK(n == 0);
    rig_stream_close(rig, stream);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

static void test_pcm_target_publication(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.formats = RIG_STREAM_FORMAT_PCM_S16;
    session.sample_rates[0] = 48000;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;
    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK);
    int16_t input[64] = { 0 }, out[32];
    size_t written;
    struct rig_stream_write_info info = { 0 };

    info.time_valid = 1;
    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written,
                                0, &info) == -RIG_ENAVAIL);
    TEST_CHECK(written == 0);
    info.time_valid = 0;
    info.flags = RIG_STREAM_TIME_FLAG_TX_TIMED;
    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written,
                                0, &info) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_CHECK(stream_ringbuf_available(&st->ringbuf) == 0);

    info.flags = RIG_STREAM_TIME_FLAG_SOB;
    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written,
                                0, &info) == RIG_OK);
    TEST_CHECK(written == 64);
    TEST_CHECK(st->tx_target_count == 1);
    TEST_CHECK(rig_stream_write(rig, st, input, 3, &written,
                                0, &info) == -RIG_EINVAL);
    TEST_CHECK(st->tx_target_count == 1);
    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written,
                                0, &info) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);
    TEST_CHECK(st->tx_target_count == 1);
    TEST_CHECK(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);
    TEST_CHECK(rig_stream_write(rig, st, input + 32, 64, &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(st->tx_target_count == 1);
    struct rig_stream_tx_target target;
    TEST_CHECK(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.sample_index == 0);
    info.flags = RIG_STREAM_TIME_FLAG_EOB;
    TEST_CHECK(rig_stream_write(rig, st, input, 0, &written, 0,
                                &info) == RIG_OK);
    TEST_CHECK(written == 0);
    TEST_CHECK(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.sample_index == 64);

    TEST_ASSERT(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);
    info.flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB;
    TEST_ASSERT(rig_stream_write(rig, st, input, sizeof(input), &written, 0,
                                 &info) == RIG_OK);
    TEST_ASSERT(written == 64);
    TEST_ASSERT(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_SOB);
    TEST_CHECK(target.sample_index == 64);
    info.flags = RIG_STREAM_TIME_FLAG_EOB;

    /* Neither a rejected retry nor a full ring ends the accepted prefix. */
    TEST_CHECK(rig_stream_write(rig, st, input + 32, 3, &written, 0,
                                &info) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    TEST_ASSERT(rig_stream_mute(rig, st) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, st, input + 32, 3, &written, 0,
                                &info) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    TEST_ASSERT(rig_stream_unmute(rig, st) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, st, input + 32, 64, &written, 0,
                                &info) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_ASSERT(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);

    /* Re-split the suffix. Only the offer containing the last frame ends it. */
    TEST_ASSERT(rig_stream_write(rig, st, input + 32, 32, &written, 0,
                                 NULL) == RIG_OK);
    TEST_CHECK(written == 32);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_ASSERT(rig_stream_write(rig, st, input + 48, 32, &written, 0,
                                 &info) == RIG_OK);
    TEST_CHECK(written == 32);
    TEST_ASSERT(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB);
    TEST_CHECK(target.sample_index == 128);
    TEST_ASSERT(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);

    /* A later unmarked write can extend the burst past the old byte count. */
    TEST_ASSERT(rig_stream_write(rig, st, input, sizeof(input), &written, 0,
                                 &info) == RIG_OK);
    TEST_ASSERT(written == 64);
    TEST_ASSERT(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);
    TEST_ASSERT(rig_stream_write(rig, st, input + 32, 64, &written, 0,
                                 NULL) == RIG_OK);
    TEST_CHECK(written == 64);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_CHECK(stream_drain_passive(rig, st, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_CHECK(rig_stream_drain(rig, st, 0) == -RIG_ETIMEOUT);
    TEST_ASSERT(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB);
    TEST_CHECK(target.sample_index == 192);
    TEST_ASSERT(stream_ringbuf_read(&st->ringbuf, out, sizeof(out), 0) == 64);
    TEST_CHECK(rig_stream_drain(rig, st, 0) == RIG_OK);
    TEST_CHECK(st->tx_target_count == 0);

    stream_mark_failed(st, RIG_COMM_REASON_LINK_TIMEOUT);
    TEST_CHECK(rig_stream_write(rig, st, input, 2, &written, 0,
                                &info) == -RIG_EIO);
    TEST_CHECK(st->tx_target_count == 0);
    rig_stream_close(rig, st);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

static void test_converted_target_follows_pending_output(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.sample_rates[0] = 48000;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;
    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK);
    TEST_ASSERT(st->conv != NULL);
    int16_t input[32];
    float out[16];

    for (int i = 0; i < 32; i++) { input[i] = (int16_t)(100 * i); }

    size_t written;
    TEST_CHECK(rig_stream_write(rig, st, input, 3, &written,
                                0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    TEST_CHECK(stream_conv_pending_frames(st->conv) == 0);
    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));
    struct rig_stream_write_info info = { 0 };
    info.flags = RIG_STREAM_TIME_FLAG_EOB;
    TEST_CHECK(rig_stream_write(rig, st, input, 0, &written, 0, &info) == RIG_OK);
    TEST_CHECK(written == 0);
    TEST_CHECK(stream_conv_pending_frames(st->conv) == 16);
    struct rig_stream_tx_target pending_target;
    TEST_CHECK(rig_stream_pop_tx_target(st, 16, &pending_target) == 0);
    TEST_CHECK(rig_stream_pop_tx_target(st, 32, &pending_target) == 1);
    TEST_CHECK(pending_target.sample_index == 32);
    TEST_CHECK(rig_stream_write(rig, st, input, 2, &written, 0,
                                &info) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_CHECK(stream_ringbuf_read(&st->ringbuf, out, sizeof(out),
                                   0) == sizeof(out));

    for (int i = 0; i < 16; i++)
    {
        TEST_CHECK(fabs(out[i] - input[i] / 32768.0) < 0.00001);
    }

    TEST_CHECK(stream_conv_pending_frames(st->conv) == 0);
    TEST_CHECK(stream_ringbuf_available(&st->ringbuf) == sizeof(out));
    TEST_CHECK(rig_stream_write(rig, st, input, 2, &written, 0,
                                &info) == RIG_OK);
    TEST_CHECK(written == 2);
    struct rig_stream_tx_target target;
    TEST_CHECK(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.sample_index == 33);
    TEST_CHECK(rig_stream_drain(rig, st, 0) == -RIG_ETIMEOUT);
    /* This format-only drain is passive; the full ring still backpressures writes. */
    TEST_CHECK(rig_stream_write(rig, st, input, 2, &written, 0,
                                &info) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);
    TEST_CHECK(st->tx_target_count == 0);
    TEST_CHECK(stream_ringbuf_read(&st->ringbuf, out, sizeof(out),
                                   0) == sizeof(out));

    for (int i = 0; i < 16; i++)
    {
        TEST_CHECK(fabs(out[i] - input[16 + i] / 32768.0) < 0.00001);
    }

    TEST_CHECK(rig_stream_drain(rig, st, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(stream_ringbuf_read(&st->ringbuf, out, sizeof(out),
                                   0) == sizeof(float));
    TEST_CHECK(rig_stream_drain(rig, st, 0) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, st, 0) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, st, input, 0, &written, 0,
                                &info) == RIG_OK);
    TEST_CHECK(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.sample_index == 33);
    TEST_CHECK(rig_stream_write(rig, st, input, 2, &written, 0, NULL) == RIG_OK);
    TEST_CHECK(written == 2);

    TEST_CHECK(rig_stream_write(rig, st, input, sizeof(input), &written, 0,
                                &info) == RIG_OK);
    TEST_CHECK(written == sizeof(input));
    TEST_ASSERT(rig_stream_pop_tx_target(st, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.sample_index == 66);
    stream_ringbuf_reset(&st->ringbuf);
    TEST_CHECK(stream_conv_pending_frames(st->conv) == 0);
    TEST_CHECK(stream_ringbuf_available(&st->ringbuf) == 0);
    TEST_CHECK(rig_stream_get_samples_written(st) == target.sample_index);
    rig_stream_close(rig, st);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

struct partial_error_writer
{
    RIG *rig;
    rig_stream_t *stream;
    size_t written;
    int result;
};

static void *write_until_failure(void *arg)
{
    struct partial_error_writer *ctx = arg;
    int16_t input[64] = { 0 };
    ctx->result = rig_stream_write(ctx->rig, ctx->stream, input, sizeof(input),
                                   &ctx->written, 1000, NULL);
    return NULL;
}

static void test_pcm_partial_progress_on_failure(void)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.formats = RIG_STREAM_FORMAT_PCM_S16;
    session.sample_rates[0] = 48000;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;
    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK);
    struct partial_error_writer ctx = { rig, st, 0, 999 };
    pthread_t thread;
    TEST_ASSERT(pthread_create(&thread, NULL, write_until_failure, &ctx) == 0);

    for (int i = 0; i < 500 && stream_ringbuf_available(&st->ringbuf) != 64; i++)
    {
        usleep(1000);
    }

    TEST_CHECK(stream_ringbuf_available(&st->ringbuf) == 64);
    stream_mark_failed(st, RIG_COMM_REASON_LINK_TIMEOUT);
    pthread_join(thread, NULL);
    TEST_CHECK(ctx.result == -RIG_EIO);
    TEST_CHECK(ctx.written == 64);
    rig_stream_close(rig, st);
    rig_stream_config_free(cfg);
    teardown_rig(rig);
}

void test_flush(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    rig_stream_open(rig, config, &stream);
    TEST_ASSERT(stream != NULL);

    /* Write data to buffer */
    int16_t samples[4] = { 1, 2, 3, 4 };
    stream_ringbuf_write(&stream->ringbuf, samples, sizeof(samples));
    TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == sizeof(samples));

    /* Flush on an unconsumed buffer should timeout (no consumer draining it) */
    int ret = rig_stream_drain(rig, stream, 20);
    TEST_CHECK(ret == -RIG_ETIMEOUT);
    TEST_MSG("flush with data and no consumer should timeout, got %d", ret);

    /* Drain the buffer manually, then flush should succeed */
    uint8_t drain[64];
    stream_ringbuf_read(&stream->ringbuf, drain, sizeof(drain), 10);
    TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == 0);

    ret = rig_stream_drain(rig, stream, 20);
    TEST_CHECK(ret == RIG_OK);
    TEST_MSG("flush on empty buffer should succeed, got %d", ret);

    rig_stream_close(rig, stream);
    rig_stream_config_free(config);
    teardown_rig(rig);
}

static void test_stream_ownership_and_direction(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);
    RIG *other = rig_init(stub_caps_with_stream.rig_model);
    TEST_ASSERT(other != NULL);
    struct rig_stream_config cfg = { 0 };
    cfg.struct_size = sizeof(cfg);
    cfg.type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg.format = RIG_STREAM_FORMAT_PCM_F32;
    cfg.sample_rate = 48000;
    cfg.channels = 1;
    rig_stream_t *rx = NULL;
    TEST_ASSERT(rig_stream_open(rig, &cfg, &rx) == RIG_OK);

    struct rig_stream_stats stats;
    struct rig_stream_write_status event;
    TEST_CHECK(rig_stream_get_stats(other, rx, &stats) == -RIG_EINVAL);
    TEST_ASSERT(rig_open(other) == RIG_OK);
    TEST_CHECK(rig_stream_get_stats(other, rx, &stats) == -RIG_EINVAL);
    TEST_CHECK(rig_stream_wait_write_status(other, rx, &event, 0) == -RIG_EINVAL);
    TEST_CHECK(rig_stream_close(other, rx) == -RIG_EINVAL);
    TEST_CHECK(rig_stream_wait_write_status(rig, rx, &event, 0) == -RIG_ENAVAIL);

    float samples[80] = { 0.5f };
    size_t n = 99;
    TEST_CHECK(rig_stream_write(rig, rx, samples, sizeof(samples), &n, 0,
                                NULL) == -RIG_EINVAL);
    TEST_CHECK(n == 0);
    TEST_CHECK(stream_ringbuf_available(&rx->ringbuf) == 0);
    struct rig_stream_metadata meta = { 0 };
    meta.field_mask = RIG_STREAM_META_VFO_FREQ;
    meta.vfo_freq = 14200000;
    stub_set_freq_calls = 0;
    TEST_CHECK(rig_stream_write_metadata(rig, rx, &meta) == -RIG_EINVAL);
    TEST_CHECK(stub_set_freq_calls == 0);

    stream_backend_write(rx, samples, sizeof(samples));
    float out[80];
    TEST_CHECK(rig_stream_read(other, rx, out, sizeof(out), &n, 0, NULL)
               == -RIG_EINVAL);
    TEST_ASSERT(rig_stream_read(rig, rx, out, sizeof(out), &n, 0, NULL)
                == RIG_OK);
    TEST_CHECK(n == sizeof(samples) && memcmp(out, samples, n) == 0);
    TEST_CHECK(rig_stream_get_stats(rig, rx, &stats) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    teardown_rig(other);
    teardown_rig(rig);
}

/* A close of a handle the registry does not know (never opened here, or a
 * stale pointer after its real close) is rejected via the table lookup rather
 * than dereferenced. The real pointer is freed by its first close, so this
 * uses a separate zeroed struct — it does not re-close the freed handle
 * (that would be undefined behaviour). */
void test_close_unknown_stream(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;
    rig_stream_t *stream = NULL;
    int ret = rig_stream_open(rig, config, &stream);
    TEST_ASSERT(ret == RIG_OK);

    /* First close of the real handle succeeds and frees it. */
    ret = rig_stream_close(rig, stream);
    TEST_CHECK(ret == RIG_OK);

    /* A handle the registry does not contain is rejected, not dereferenced. */
    struct rig_stream unknown;
    memset(&unknown, 0, sizeof(unknown));
    unknown.type = RIG_STREAM_TYPE_AUDIO_RX;
    ret = rig_stream_close(rig, &unknown);
    TEST_CHECK(ret == -RIG_EINVAL);
    TEST_MSG("Close of unknown handle should return -RIG_EINVAL, got %d", ret);

    rig_stream_config_free(config);
    teardown_rig(rig);
}


static int failed_close_calls;

static int stub_stream_close_failed(RIG *rig, struct rig_stream *stream)
{
    (void)rig;
    (void)stream;
    ++failed_close_calls;
    return -RIG_EIO;
}

void test_close_error_releases_stream(void)
{
    static struct rig_caps caps;
    caps = stub_caps_with_stream;
    caps.rig_model = 8;
    caps.stream_close = stub_stream_close_failed;
    failed_close_calls = 0;
    RIG *rig = setup_rig(&caps);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps profile = stub_stream_caps[0];
    profile.max_streams = 1;
    TEST_ASSERT(stream_set_session_caps(rig, &profile, 1) == RIG_OK);
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_RX;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = 48000;
    config->channels = 1;

    for (int i = 0; i < 2; ++i)
    {
        rig_stream_t *stream = NULL;
        TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, stream) == -RIG_EIO);
        stream = NULL;
        TEST_CHECK(failed_close_calls == i + 1);
    }

    rig_stream_config_free(config);
    teardown_rig(rig);
    TEST_CHECK(failed_close_calls == 2);
}

/* The generic (frontend, all-streams) stream conf tokens round-trip through
 * rig_set_conf / rig_get_conf2 and reject out-of-range input. */
void test_stream_conf_tokens(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);
    char val[32];

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_TRANSPORT_BUFFER_MS, "500") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_TRANSPORT_BUFFER_MS, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "500") == 0);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_TRANSPORT_BUFFER_BYTES,
                            "1048576") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_TRANSPORT_BUFFER_BYTES, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "1048576") == 0);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_METADATA_REFRESH, "200") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_METADATA_REFRESH, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "200") == 0);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_METADATA_INTERVAL, "50") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_METADATA_INTERVAL, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "50") == 0);

    /* Resampler quality: combo advertises lowercase values and defaults to
     * medium, accepts any ASCII case, reads back canonical lowercase, and
     * rejects invalid values while keeping the previous setting. */
    const struct confparams *qcfp = rig_confparam_lookup(rig,
                                    "stream_resample_quality");
    TEST_ASSERT(qcfp != NULL);
    TEST_CHECK(qcfp->type == RIG_CONF_COMBO);
    TEST_CHECK(strcmp(qcfp->dflt, "medium") == 0);
    TEST_CHECK(qcfp->u.c.combostr[0] != NULL
               && strcmp(qcfp->u.c.combostr[0], "medium") == 0);
    TEST_CHECK(qcfp->u.c.combostr[1] != NULL
               && strcmp(qcfp->u.c.combostr[1], "best") == 0);
    TEST_CHECK(qcfp->u.c.combostr[2] != NULL
               && strcmp(qcfp->u.c.combostr[2], "fast") == 0);
    TEST_CHECK(qcfp->u.c.combostr[3] == NULL);

    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_RESAMPLE_QUALITY, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "medium") == 0);
    TEST_MSG("default quality: got '%s', expected 'medium'", val);

    const struct
    {
        const char *input;
        const char *expected;
    } quality_cases[] =
    {
        { "best", "best" },
        { "BEST", "best" },
        { "Best", "best" },
        { "medium", "medium" },
        { "MEDIUM", "medium" },
        { "MeDiUm", "medium" },
        { "fast", "fast" },
        { "FAST", "fast" },
        { "Fast", "fast" },
    };

    for (size_t i = 0; i < sizeof(quality_cases) / sizeof(quality_cases[0]); ++i)
    {
        TEST_CHECK(rig_set_conf(rig, TOK_STREAM_RESAMPLE_QUALITY,
                                quality_cases[i].input) == RIG_OK);
        TEST_MSG("set quality '%s' failed", quality_cases[i].input);
        TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_RESAMPLE_QUALITY, val,
                                 sizeof(val)) == RIG_OK);
        TEST_CHECK(strcmp(val, quality_cases[i].expected) == 0);
        TEST_MSG("quality '%s': got '%s', expected '%s'",
                 quality_cases[i].input, val, quality_cases[i].expected);
    }

    const char *invalid_qualities[] = { "bogus", "", "best ", " fast" };

    for (size_t i = 0;
            i < sizeof(invalid_qualities) / sizeof(invalid_qualities[0]); ++i)
    {
        TEST_CHECK(rig_set_conf(rig, TOK_STREAM_RESAMPLE_QUALITY,
                                invalid_qualities[i]) == -RIG_EINVAL);
        TEST_MSG("expected -RIG_EINVAL for '%s'", invalid_qualities[i]);
        TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_RESAMPLE_QUALITY, val,
                                 sizeof(val)) == RIG_OK);
        TEST_CHECK(strcmp(val, "fast") == 0);
        TEST_MSG("after rejected set '%s': got '%s', expected 'fast'",
                 invalid_qualities[i], val);
    }

    /* out-of-range rejected */
    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_TRANSPORT_BUFFER_MS,
                            "-1") == -RIG_EINVAL);

    /* stream_source_id: -1 = unset/derive (default), 0 = emit unset on the
     * wire, 1..65535 = explicit ID */
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_SOURCE_ID, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "-1") == 0);
    TEST_MSG("default: got %s, expected -1", val);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_SOURCE_ID, "7") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_SOURCE_ID, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "7") == 0);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_SOURCE_ID, "0") == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, TOK_STREAM_SOURCE_ID, val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "0") == 0);

    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_SOURCE_ID, "-1") == RIG_OK);

    /* out-of-range rejected */
    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_SOURCE_ID, "65536") == -RIG_EINVAL);
    TEST_CHECK(rig_set_conf(rig, TOK_STREAM_SOURCE_ID, "-2") == -RIG_EINVAL);

    teardown_rig(rig);
}


/* Close-while-blocked-reader: a reader parked in rig_stream_read() with a long
 * timeout must be woken by a concurrent rig_stream_close() (returning promptly,
 * not after the full timeout) and must not touch freed memory. */
struct close_race_ctx
{
    RIG *rig;
    rig_stream_t *stream;
    int read_ret;
    size_t got;
    /* When the reader entered rig_stream_read(), and a flag published after
     * it so a waiting test that sees the flag has the timestamp too. Without
     * this the test can only guess that the reader got there, and a reader
     * that never started looks exactly like one the close released. */
    int64_t entered_ms;
    HAMLIB_ATOMIC int entered;
    int64_t returned_ms;
};

static int64_t api_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Wait for the reader to reach its read call, or give up. */
static int wait_entered(struct close_race_ctx *c, int timeout_ms)
{
    int waited;

    for (waited = 0; waited < timeout_ms && !c->entered; waited += 5)
    {
        usleep(5 * 1000);
    }

    return c->entered;
}

static void *blocked_reader(void *arg)
{
    struct close_race_ctx *c = arg;
    unsigned char buf[256];
    size_t got = 0;

    c->entered_ms = api_now_ms();
    c->entered = 1;
    c->read_ret = rig_stream_read(c->rig, c->stream, buf, sizeof(buf),
                                  &got, 5000, NULL);
    c->returned_ms = api_now_ms();
    c->got = got;
    return NULL;
}

/* Reader with an infinite (timeout_ms < 0) wait, plus a done flag so the test
 * can confirm it actually blocks rather than returning early or spinning. */
static volatile int block_forever_done;

static void *block_forever_reader(void *arg)
{
    struct close_race_ctx *c = arg;
    unsigned char buf[256];
    size_t got = 0;

    c->entered_ms = api_now_ms();
    c->entered = 1;
    c->read_ret = rig_stream_read(c->rig, c->stream, buf, sizeof(buf),
                                  &got, -1, NULL);
    c->got = got;
    block_forever_done = 1;
    return NULL;
}

/* timeout_ms < 0 must block indefinitely (no instant timeout, no busy-spin)
 * and be released by close. */
void test_read_block_forever_until_close(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    struct close_race_ctx ctx = { rig, stream, 999, 0 };
    block_forever_done = 0;
    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, block_forever_reader, &ctx) == 0);

    /* "Still blocking" only says something once the reader is actually in the
     * read; otherwise a thread that never ran reads as one that blocked. */
    TEST_CHECK_(wait_entered(&ctx, 2000), "the reader never reached its read");

    usleep(200 * 1000);
    TEST_CHECK_(block_forever_done == 0,
                "read(timeout<0) returned before any data or close");

    /* Close releases the blocked reader. */
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    pthread_join(th, NULL);

    TEST_CHECK(block_forever_done == 1);
    TEST_CHECK(ctx.read_ret == -RIG_ENAVAIL);
    TEST_CHECK(ctx.got == 0);

    teardown_rig(rig);
}

void test_close_wakes_blocked_reader(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    struct close_race_ctx ctx = { rig, stream, 999, 0 };
    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, blocked_reader, &ctx) == 0);

    /* The reader has to be in the read for the close to race it at all: a
     * reader that never started would be refused by the registry and return
     * the same -RIG_ENAVAIL, so the test would pass having exercised
     * nothing. */
    TEST_CHECK_(wait_entered(&ctx, 2000), "the reader never reached its read");

    int64_t closed_ms = api_now_ms();
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    pthread_join(th, NULL);

    TEST_CHECK_(ctx.entered_ms <= closed_ms,
                "the read began %lld ms after the close",
                (long long)(ctx.entered_ms - closed_ms));

    /* Woken by close, not by its own 5 s timeout. */
    TEST_CHECK_(ctx.returned_ms - ctx.entered_ms < 4000,
                "the read took %lld ms, so it timed out rather than being "
                "woken", (long long)(ctx.returned_ms - ctx.entered_ms));
    TEST_CHECK(ctx.read_ret == -RIG_ENAVAIL);
    TEST_CHECK(ctx.got == 0);

    teardown_rig(rig);
}


static rig_stream_t *open_audio_rx_stub(RIG *rig)
{
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    rig_stream_t *stream = NULL;

    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    return stream;
}

struct drain_call
{
    RIG *rig;
    rig_stream_t *stream;
    int result;
    HAMLIB_ATOMIC int done;
};

static void *blocking_drain(void *arg)
{
    struct drain_call *call = arg;
    call->result = rig_stream_drain(call->rig, call->stream, -1);
    call->done = 1;
    return NULL;
}

static void *close_stream(void *arg)
{
    struct drain_call *call = arg;
    call->result = rig_stream_close(call->rig, call->stream);
    return NULL;
}

struct native_pcm_write
{
    RIG *rig;
    rig_stream_t *stream;
    size_t accepted;
    int result;
    HAMLIB_ATOMIC int done;
};

static void *write_native_pcm_burst(void *arg)
{
    struct native_pcm_write *call = arg;
    int16_t samples[64];

    for (int i = 0; i < 64; ++i) { samples[i] = (int16_t)i; }

    struct rig_stream_write_info info =
    {
        .flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB,
    };

    call->result = rig_stream_write(call->rig, call->stream, samples,
                                    sizeof(samples), &call->accepted, -1, &info);

    call->done = 1;

    return NULL;
}

static void check_native_pcm_partial_write_and_drain(int cancel)
{
    RIG *rig = setup_rig(&stub_caps_ratio_stream);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_caps session = stub_ratio_stream_caps[1];
    session.formats = RIG_STREAM_FORMAT_PCM_S16;
    session.sample_rates[0] = 48000;
    TEST_ASSERT(stream_set_session_caps(rig, &session, 1) == RIG_OK);
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 64;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);
    TEST_ASSERT(stream->conv == NULL);

    struct native_pcm_write write = { .rig = rig, .stream = stream };
    struct drain_call drain = { .rig = rig, .stream = stream };
    struct drain_call close = { .rig = rig, .stream = stream };
    pthread_t writer, drainer, closer;
    TEST_ASSERT(pthread_create(&writer, NULL, write_native_pcm_burst, &write) == 0);

    int64_t deadline = api_now_ms() + 5000;

    while (stream_ringbuf_available(&stream->ringbuf) < 64
            && !write.done && api_now_ms() < deadline)
    {
        usleep(1000);
    }

    TEST_CHECK(stream_ringbuf_available(&stream->ringbuf) == 64);
    TEST_CHECK(!write.done);
    struct rig_stream_tx_target target;
    TEST_CHECK(rig_stream_pop_tx_target(stream, 0, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_SOB);
    TEST_CHECK(rig_stream_drain(rig, stream, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_drain(rig, stream, 5) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_pop_tx_target(stream, UINT64_MAX, &target) == 0);
    TEST_ASSERT(pthread_create(&drainer, NULL, blocking_drain, &drain) == 0);

    /* Both callers must hold their references before close or consumption. */
    struct rig_stream_state *ss = STATE(rig)->stream_state;
    int active;
    deadline = api_now_ms() + 5000;

    do
    {
        pthread_mutex_lock(&ss->stream_mutex);
        active = stream->in_use;
        pthread_mutex_unlock(&ss->stream_mutex);

        if (active == 2) { break; }

        usleep(1000);
    }
    while (api_now_ms() < deadline);

    TEST_ASSERT(active == 2);
    TEST_CHECK(!drain.done);

    if (!cancel)
    {
        int16_t out[64];

        for (int i = 0; i < 64; i += 32)
        {
            TEST_ASSERT(stream_ringbuf_read(&stream->ringbuf, out + i, 64,
                                            5000) == 64);
        }

        for (int i = 0; i < 64; ++i) { TEST_CHECK(out[i] == i); }
    }
    else
    {
        TEST_ASSERT(pthread_create(&closer, NULL, close_stream, &close) == 0);
    }

    deadline = api_now_ms() + 5000;

    while ((!write.done || !drain.done) && api_now_ms() < deadline)
    {
        usleep(1000);
    }

    if (!TEST_CHECK_(write.done && drain.done, "a stream call remained blocked"))
    {
        exit(EXIT_FAILURE);
    }

    pthread_join(writer, NULL);
    pthread_join(drainer, NULL);

    if (cancel)
    {
        pthread_join(closer, NULL);
        TEST_CHECK(write.result == -RIG_ENAVAIL);
        TEST_CHECK(write.accepted == 64);
        TEST_CHECK(drain.result == -RIG_ENAVAIL);
        TEST_CHECK(close.result == RIG_OK);
    }
    else
    {
        TEST_CHECK(write.result == RIG_OK);
        TEST_CHECK(write.accepted == 128);
        TEST_CHECK(drain.result == RIG_OK);
        TEST_ASSERT(rig_stream_pop_tx_target(stream, UINT64_MAX, &target) == 1);
        TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB);
        TEST_CHECK(target.sample_index == 64);
        TEST_CHECK(rig_stream_pop_tx_target(stream, UINT64_MAX, &target) == 0);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    }

    teardown_rig(rig);
}

static void test_native_pcm_partial_write_and_drain(void)
{
    check_native_pcm_partial_write_and_drain(0);
    check_native_pcm_partial_write_and_drain(1);
}

static void check_close_releases_drain(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_state *ss = STATE(rig)->stream_state;
    struct drain_call drain = { .rig = rig, .stream = stream };
    struct drain_call close_call = { .rig = rig, .stream = stream };
    pthread_t drainer, closer;
    TEST_ASSERT(pthread_create(&drainer, NULL, blocking_drain, &drain) == 0);

    int64_t deadline = api_now_ms() + 5000;
    int referenced;

    do
    {
        pthread_mutex_lock(&ss->stream_mutex);
        referenced = stream->in_use > 0;
        pthread_mutex_unlock(&ss->stream_mutex);

        if (referenced && (stream->conversions & RIG_STREAM_CONV_RATE))
        {
            pthread_mutex_lock(&stream->ringbuf.lock);
            referenced = stream->tx_draining;
            pthread_mutex_unlock(&stream->ringbuf.lock);
        }

        if (referenced || drain.done)
        {
            break;
        }

        usleep(1000);
    }
    while (api_now_ms() < deadline);

    if (!TEST_CHECK_(referenced, "drain did not hold a reference to the stream"))
    {
        exit(EXIT_FAILURE);
    }

    TEST_ASSERT(pthread_create(&closer, NULL, close_stream, &close_call) == 0);
    deadline = api_now_ms() + 5000;

    while (!drain.done && api_now_ms() < deadline)
    {
        usleep(1000);
    }

    if (!TEST_CHECK_(drain.done, "close did not release the blocked drain"))
    {
        /* Both calls may still own the fixture. */
        exit(EXIT_FAILURE);
    }

    pthread_join(drainer, NULL);
    pthread_join(closer, NULL);
    TEST_CHECK(drain.result == -RIG_ENAVAIL);
    TEST_CHECK(close_call.result == RIG_OK);
}

static void test_rx_drain_close(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *rx = open_audio_rx_stub(rig);
    int16_t sample = 1200;
    TEST_ASSERT(stream_backend_write(rx, &sample,
                                     sizeof(sample)) == sizeof(sample));
    check_close_releases_drain(rig, rx);
    teardown_rig(rig);
}

static long ms_since(const struct timespec *t0)
{
    struct timespec t1;

    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1000
           + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

/* A reader in a timed wait wakes as soon as the source is marked failed: it
 * gets -RIG_EIO well before its deadline, no underrun is booked against the
 * dead stream, and the reason shows in the stats. */
void test_failed_wakes_timed_reader(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *stream = open_audio_rx_stub(rig);
    unsigned char buf[64];
    size_t got = 0;

    /* Produce and drain, so a starved wait would otherwise count. */
    memset(buf, 1, sizeof(buf));
    stream_backend_write(stream, buf, 32);
    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100,
                               NULL) == RIG_OK);

    struct close_race_ctx ctx = { rig, stream, 999, 0 };
    struct timespec t0;
    pthread_t th;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    TEST_ASSERT(pthread_create(&th, NULL, blocked_reader, &ctx) == 0);
    usleep(150 * 1000);
    stream_mark_failed(stream, RIG_COMM_REASON_LINK_TIMEOUT);
    pthread_join(th, NULL);

    TEST_CHECK_(ctx.read_ret == -RIG_EIO, "read returned %d", ctx.read_ret);
    TEST_CHECK_(ms_since(&t0) < 2000, "woke after %ld ms (deadline 5000)",
                ms_since(&t0));

    struct rig_stream_stats st;
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.underruns == 0, "underruns=%u", st.underruns);
    TEST_CHECK_(st.fail_reason == RIG_COMM_REASON_LINK_TIMEOUT,
                "fail_reason=%u", st.fail_reason);

    rig_stream_close(rig, stream);
    teardown_rig(rig);
}

/* Data produced before the failure is still delivered; -RIG_EIO follows once
 * the ring is empty, and keeps coming. The first reason recorded wins. */
void test_failed_read_drains_then_eio(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *stream = open_audio_rx_stub(rig);
    unsigned char buf[64];
    size_t got = 0;

    memset(buf, 7, sizeof(buf));
    stream_backend_write(stream, buf, 40);
    stream_mark_failed(stream, RIG_COMM_REASON_PEER_DISCONNECT);
    stream_mark_failed(stream, RIG_COMM_REASON_SOCKET_ERROR);

    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100,
                               NULL) == RIG_OK);
    TEST_CHECK_(got == 40, "got=%zu", got);

    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100,
                               NULL) == -RIG_EIO);
    TEST_CHECK(got == 0);
    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), &got, -1,
                               NULL) == -RIG_EIO);

    struct rig_stream_stats st;
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK(st.fail_reason == RIG_COMM_REASON_PEER_DISCONNECT);
    TEST_CHECK(st.underruns == 0);

    rig_stream_close(rig, stream);
    teardown_rig(rig);
}

/* With both closing and failed set, both result paths agree on -RIG_ENAVAIL:
 * a deliberate close is the application's own action, not an I/O error. */
void test_closing_wins_over_failed(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *stream = open_audio_rx_stub(rig);
    unsigned char buf[64];
    size_t got = 0;

    /* Pre-wait path: both flags already set. */
    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->ringbuf.closing = 1;
    stream->ringbuf.failed = 1;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    TEST_CHECK(rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100,
                               NULL) == -RIG_ENAVAIL);

    /* Post-wait path: a blocked reader woken with both flags set. */
    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->ringbuf.closing = 0;
    stream->ringbuf.failed = 0;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    struct close_race_ctx ctx = { rig, stream, 999, 0 };
    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, blocked_reader, &ctx) == 0);
    usleep(150 * 1000);

    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->ringbuf.failed = 1;
    stream->ringbuf.closing = 1;
    pthread_cond_broadcast(&stream->ringbuf.data_available);
    pthread_mutex_unlock(&stream->ringbuf.lock);
    pthread_join(th, NULL);

    TEST_CHECK_(ctx.read_ret == -RIG_ENAVAIL, "read returned %d",
                ctx.read_ret);

    pthread_mutex_lock(&stream->ringbuf.lock);
    stream->ringbuf.closing = 0;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    rig_stream_close(rig, stream);
    teardown_rig(rig);
}


/* The drain-then-EIO rule holds for codec streams too: a whole frame received
 * before the failure is still read, and nothing produced after it enters. */
void test_failed_codec_read_drains_then_eio(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    rig_stream_t *st = NULL;

    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK && st != NULL);
    rig_stream_config_free(cfg);

    uint8_t frame[120], buf[2048];
    size_t got = 0;

    memset(frame, 0x33, sizeof(frame));
    TEST_CHECK(stream_backend_write_frame(st, frame, sizeof(frame), 960)
               == (ssize_t)sizeof(frame));

    stream_mark_failed(st, RIG_COMM_REASON_SOCKET_ERROR);

    /* Produced after the failure: refused. */
    TEST_CHECK(stream_backend_write_frame(st, frame, sizeof(frame), 960) == 0);

    TEST_CHECK(rig_stream_read(rig, st, buf, sizeof(buf), &got, 100, NULL)
               == RIG_OK);
    TEST_CHECK_(got == sizeof(frame), "got %zu", got);
    TEST_CHECK(rig_stream_read(rig, st, buf, sizeof(buf), &got, 100, NULL)
               == -RIG_EIO);

    rig_stream_close(rig, st);
    teardown_rig(rig);
}


/* A concealed loss is reported in the application's sample domain: a backend
 * running at 48 kHz that conceals 4800 native samples on a stream the
 * application opened at 16 kHz has concealed 1600 of its samples. */
void test_fill_gap_scaled_under_rate_conversion(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    rig_stream_t *stream = NULL;

    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 16000;
    cfg->channels = 1;

    if (rig_stream_open(rig, cfg, &stream) != RIG_OK)
    {
        /* Rate conversion not available in this build. */
        rig_stream_config_free(cfg);
        teardown_rig(rig);
        return;
    }

    rig_stream_config_free(cfg);
    TEST_CHECK(rig_stream_get_conversions(stream) & RIG_STREAM_CONV_RATE);
    TEST_CHECK(stream->backend_config.sample_rate == 48000);

    TEST_CHECK(stream_fill_gap(stream, 4800, RIG_STREAM_DROP_GAP) == RIG_OK);

    struct rig_stream_stats st;
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.concealed_samples_gap == 1600, "concealed=%llu",
                (unsigned long long)st.concealed_samples_gap);
    TEST_CHECK(st.gaps == 1);

    rig_stream_close(rig, stream);
    teardown_rig(rig);
}


struct codec_writer_ctx
{
    RIG *rig;
    rig_stream_t *stream;
    int ret;
    size_t written;
};

static void *blocked_codec_writer(void *arg)
{
    struct codec_writer_ctx *c = arg;
    struct rig_stream_write_info winfo;
    uint8_t frame[400];

    memset(&winfo, 0, sizeof(winfo));
    winfo.codec_frame_samples = 480;
    memset(frame, 0x11, sizeof(frame));
    c->ret = rig_stream_write(c->rig, c->stream, frame, sizeof(frame),
                              &c->written, 5000, &winfo);
    return NULL;
}

static rig_stream_t *open_full_codec_tx(RIG *rig)
{
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_OPUS;
    cfg->sample_rate = 48000;
    cfg->channels = 1;
    cfg->buffer_bytes = 1024;

    rig_stream_t *st = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &st) == RIG_OK && st != NULL);
    rig_stream_config_free(cfg);

    /* Fill the ring so the next codec write has to wait for space. */
    struct rig_stream_write_info winfo;
    uint8_t frame[400];
    size_t written = 0;
    memset(&winfo, 0, sizeof(winfo));
    winfo.codec_frame_samples = 480;
    memset(frame, 0x22, sizeof(frame));
    TEST_ASSERT(rig_stream_write(rig, st, frame, sizeof(frame), &written, 0,
                                 &winfo) == RIG_OK);
    TEST_ASSERT(rig_stream_write(rig, st, frame, sizeof(frame), &written, 0,
                                 &winfo) == RIG_OK);
    TEST_ASSERT(rig_stream_write(rig, st, frame, sizeof(frame), &written, 0,
                                 &winfo) == -RIG_ETIMEOUT);
    return st;
}

/* The stub has no consumer, so a writer that holds a reference can only
 * return when the stream stops or the write times out. */
static void wait_for_codec_writer(struct codec_writer_ctx *ctx)
{
    struct rig_stream_state *ss = STATE(ctx->rig)->stream_state;
    int64_t deadline = api_now_ms() + 3000;
    int in_use;

    do
    {
        pthread_mutex_lock(&ss->stream_mutex);
        in_use = ctx->stream->in_use;
        pthread_mutex_unlock(&ss->stream_mutex);

        if (in_use)
        {
            return;
        }

        usleep(1000);
    }
    while (api_now_ms() < deadline);

    TEST_ASSERT_(in_use, "writer never acquired the stream");
}

void test_close_wakes_blocked_codec_writer(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *st = open_full_codec_tx(rig);
    struct codec_writer_ctx ctx = { rig, st, 999, SIZE_MAX };
    pthread_t th;

    TEST_ASSERT(pthread_create(&th, NULL, blocked_codec_writer, &ctx) == 0);
    wait_for_codec_writer(&ctx);
    TEST_CHECK(rig_stream_close(rig, st) == RIG_OK);
    pthread_join(th, NULL);
    TEST_CHECK(ctx.ret == -RIG_ENAVAIL);
    TEST_CHECK(ctx.written == 0);
    teardown_rig(rig);
}

/* The TX side of the same contract: a writer waiting for ring space wakes with
 * -RIG_EIO, later writes are refused outright, and the write-status waiter
 * delivers the events recorded before the failure and then -RIG_EIO. */
void test_failed_tx_write_and_status(void)
{
    RIG *rig = setup_rig(&stub_caps_codec_stream);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *st = open_full_codec_tx(rig);

    struct rig_stream_write_status ev;
    memset(&ev, 0, sizeof(ev));
    ev.event = RIG_STREAM_WRITE_EVENT_UNDERRUN;
    stream_record_write_status(st, &ev, 0);

    struct codec_writer_ctx ctx = { rig, st, 999, SIZE_MAX };
    struct timespec t0;
    pthread_t th;

    TEST_ASSERT(pthread_create(&th, NULL, blocked_codec_writer, &ctx) == 0);
    wait_for_codec_writer(&ctx);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    stream_mark_failed(st, RIG_COMM_REASON_LINK_TIMEOUT);
    pthread_join(th, NULL);

    TEST_CHECK_(ctx.ret == -RIG_EIO, "blocked write returned %d", ctx.ret);
    TEST_CHECK(ctx.written == 0);
    TEST_CHECK_(ms_since(&t0) < 2000, "writer woke after %ld ms",
                ms_since(&t0));

    uint8_t frame = 0;
    size_t written = SIZE_MAX;
    TEST_CHECK(rig_stream_write(rig, st, &frame, sizeof(frame), &written, 0,
                                NULL) == -RIG_EIO);
    TEST_CHECK(written == 0);

    struct rig_stream_write_status got;
    TEST_CHECK(rig_stream_wait_write_status(rig, st, &got, 100) == RIG_OK);
    TEST_CHECK(got.event == RIG_STREAM_WRITE_EVENT_UNDERRUN);
    TEST_CHECK(rig_stream_wait_write_status(rig, st, &got, 1000)
               == -RIG_EIO);

    rig_stream_close(rig, st);
    teardown_rig(rig);
}


struct inflight_ctx { RIG *rig; rig_stream_t *stream; };

static void *inflight_reader(void *arg)
{
    struct inflight_ctx *c = arg;
    unsigned char buf[64];
    size_t got = 0;
    rig_stream_read(c->rig, c->stream, buf, sizeof(buf), &got, 0, NULL);
    return NULL;
}

/* The in-use guard must make rig_stream_close() wait for a non-blocked call
 * that is in flight (here, inside the backend read hook) before it frees the
 * stream. Without the guard, close would free the stream while the read is
 * still running. */
void test_close_waits_for_inflight_call(void)
{
    RIG *rig = setup_rig(&stub_caps_slow_read);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->sample_rate = 48000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    slow_read_in_progress = 0;
    slow_read_done = 0;

    struct inflight_ctx ctx = { rig, stream };
    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, inflight_reader, &ctx) == 0);

    /* Wait until the reader is inside the backend read hook. */
    while (!slow_read_in_progress)
    {
        usleep(1000);
    }

    /* Close must block until the in-flight read returns. */
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    TEST_CHECK_(slow_read_done == 1,
                "close returned before the in-flight read completed");

    pthread_join(th, NULL);
    teardown_rig(rig);
}


struct cancel_hook_ctx
{
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int drain_entered;
    int drain_returned;
    int cancel_calls;
    int cancel_saw_closing;
    int cancel_saw_failed;
    uint32_t cancel_saw_reason;
    int cancel_before_close_hook;
    int close_hook_calls;
    int close_hook_saw_drain_returned;
};

static void test_cancel_cb(struct rig_stream *stream)
{
    struct cancel_hook_ctx *ctx = stream->backend_priv;
    pthread_mutex_lock(&ctx->lock);
    ctx->cancel_calls++;
    ctx->cancel_saw_closing = stream->ringbuf.closing;
    ctx->cancel_saw_failed = stream->ringbuf.failed;
    ctx->cancel_saw_reason = stream->fail_reason;

    if (ctx->close_hook_calls == 0)
    {
        ctx->cancel_before_close_hook = 1;
    }

    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
}

static int cancel_test_drain_hook(RIG *rig, struct rig_stream *stream,
                                  int timeout_ms)
{
    (void)rig;
    struct cancel_hook_ctx *ctx = stream->backend_priv;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms > 0 ? (timeout_ms + 999) / 1000 : 5;

    pthread_mutex_lock(&ctx->lock);
    ctx->drain_entered = 1;
    pthread_cond_broadcast(&ctx->cond);

    while (ctx->cancel_calls == 0)
    {
        if (pthread_cond_timedwait(&ctx->cond, &ctx->lock, &deadline)
                == ETIMEDOUT)
        {
            ctx->drain_returned = 1;
            pthread_mutex_unlock(&ctx->lock);
            return -RIG_ETIMEOUT;
        }
    }

    ctx->drain_returned = 1;
    pthread_mutex_unlock(&ctx->lock);
    return -RIG_ENAVAIL;
}

static int cancel_test_close_hook(RIG *rig, struct rig_stream *stream)
{
    (void)rig;
    struct cancel_hook_ctx *ctx = stream->backend_priv;
    pthread_mutex_lock(&ctx->lock);
    ctx->close_hook_calls++;
    ctx->close_hook_saw_drain_returned = ctx->drain_returned;
    pthread_mutex_unlock(&ctx->lock);
    return RIG_OK;
}

struct cancel_drain_thread_ctx
{
    RIG *rig;
    rig_stream_t *stream;
    int ret;
};

static void *cancel_drain_thread(void *arg)
{
    struct cancel_drain_thread_ctx *d = arg;
    d->ret = rig_stream_drain(d->rig, d->stream, 5000);
    return NULL;
}

/* stream_teardown() must invoke stream->cancel under ringbuf.lock before
 * waiting for in-flight API calls (such as a blocking stream_drain hook) and
 * before calling backend stream_close(). */
void test_cancel_runs_on_close_before_inflight_drain(void)
{
    struct rig_caps caps = stub_caps_ratio_stream;
    caps.stream_drain = cancel_test_drain_hook;
    caps.stream_close = cancel_test_close_hook;

    RIG *rig = setup_rig(&caps);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->sample_rate = 2056000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    struct cancel_hook_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.cond, NULL);

    stream->backend_priv = &ctx;
    stream->cancel = test_cancel_cb;

    struct cancel_drain_thread_ctx dctx = { rig, stream, RIG_OK };
    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, cancel_drain_thread, &dctx) == 0);

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&ctx.lock);

    while (!ctx.drain_entered)
    {
        if (pthread_cond_timedwait(&ctx.cond, &ctx.lock, &deadline)
                == ETIMEDOUT)
        {
            break;
        }
    }

    int entered = ctx.drain_entered;
    pthread_mutex_unlock(&ctx.lock);
    TEST_ASSERT(entered == 1);

    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    pthread_join(th, NULL);

    TEST_CHECK(dctx.ret == -RIG_ENAVAIL);
    TEST_CHECK(ctx.cancel_calls == 1);
    TEST_CHECK(ctx.cancel_saw_closing == 1);
    TEST_CHECK(ctx.cancel_saw_failed == 0);
    TEST_CHECK(ctx.cancel_before_close_hook == 1);
    TEST_CHECK(ctx.close_hook_calls == 1);
    TEST_CHECK(ctx.close_hook_saw_drain_returned == 1);

    pthread_cond_destroy(&ctx.cond);
    pthread_mutex_destroy(&ctx.lock);
    teardown_rig(rig);
}

/* stream_mark_failed() must invoke stream->cancel once on the first failure
 * with failed and fail_reason visible, and neither a repeat failure nor a
 * later rig_stream_close() may invoke it again. */
void test_cancel_runs_once_on_failure_before_close(void)
{
    struct rig_caps caps = stub_caps_ratio_stream;
    caps.stream_close = cancel_test_close_hook;

    RIG *rig = setup_rig(&caps);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_F32;
    cfg->sample_rate = 2056000;
    cfg->channels = 1;

    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &stream) == RIG_OK);
    rig_stream_config_free(cfg);

    struct cancel_hook_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.cond, NULL);

    stream->backend_priv = &ctx;
    stream->cancel = test_cancel_cb;

    stream_mark_failed(stream, RIG_COMM_REASON_PEER_DISCONNECT);

    TEST_CHECK(ctx.cancel_calls == 1);
    TEST_CHECK(ctx.cancel_saw_failed == 1);
    TEST_CHECK(ctx.cancel_saw_closing == 0);
    TEST_CHECK(ctx.cancel_saw_reason == RIG_COMM_REASON_PEER_DISCONNECT);
    TEST_CHECK(ctx.cancel_before_close_hook == 1);

    stream_mark_failed(stream, RIG_COMM_REASON_LINK_TIMEOUT);
    TEST_CHECK(ctx.cancel_calls == 1);

    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    TEST_CHECK(ctx.cancel_calls == 1);
    TEST_CHECK(ctx.close_hook_calls == 1);

    pthread_cond_destroy(&ctx.cond);
    pthread_mutex_destroy(&ctx.lock);
    teardown_rig(rig);
}


/* Layout contract for the publicly indexable caps struct: exact-width
 * fields, no hidden padding anywhere, the 64-bit flags word 8-aligned by
 * construction, reserve tail-only. sizeof is FROZEN for the ABI major
 * (rig_caps.stream_caps is legally indexed by applications), so a
 * failure here is an ABI event, not a test to update. */
void test_caps_struct_layout(void)
{
    TEST_CHECK(offsetof(struct rig_stream_caps, sample_rates) == 8);
    TEST_CHECK(offsetof(struct rig_stream_caps, channels) == 136);
    TEST_CHECK(offsetof(struct rig_stream_caps, max_streams) == 200);
    TEST_CHECK(offsetof(struct rig_stream_caps, caps_flags) == 208);
    TEST_CHECK(offsetof(struct rig_stream_caps, native_formats) == 216);
    TEST_CHECK(offsetof(struct rig_stream_caps, native_channels) == 348);
    TEST_CHECK(offsetof(struct rig_stream_caps, _reserved32) == 412);
    TEST_CHECK(offsetof(struct rig_stream_caps, _reserved) == 416);
    TEST_CHECK(sizeof(struct rig_stream_caps) == 448);
    TEST_MSG("sizeof = %zu", sizeof(struct rig_stream_caps));
}

void test_struct_size_gate(void)
{
    RIG *rig = setup_rig(&stub_caps_with_stream);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config cfg;
    rig_stream_t *stream = NULL;

    /* struct_size == 0 (config not from the allocator) is rejected. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg.format = RIG_STREAM_FORMAT_PCM_S16;
    cfg.sample_rate = 48000;
    cfg.channels = 1;
    cfg.struct_size = 0;
    TEST_CHECK(rig_stream_open(rig, &cfg, &stream) == -RIG_EINVAL);

    /* NULL out-pointer is rejected. */
    cfg.struct_size = sizeof(cfg);
    TEST_CHECK(rig_stream_open(rig, &cfg, NULL) == -RIG_EINVAL);

    size_t minimum = offsetof(struct rig_stream_config, frame_samples);
    size_t invalid[] =
    {
        minimum - sizeof(cfg.channels), minimum - 1, minimum + 1,
        offsetof(struct rig_stream_config, buffer_bytes) + 1,
        offsetof(struct rig_stream_config, require_native) + 2
    };

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        cfg.struct_size = invalid[i];
        TEST_CASE_("size %zu", cfg.struct_size);
        TEST_ASSERT(rig_stream_open(rig, &cfg, &stream) == -RIG_EINVAL);
    }

    if (sizeof(size_t) == 8)
    {
        TEST_CHECK(sizeof(cfg) == 72);
        cfg.struct_size = offsetof(struct rig_stream_config, buffer_bytes) + 4;
        TEST_CHECK(rig_stream_open(rig, &cfg, &stream) == -RIG_EINVAL);
    }
    else
    {
        TEST_CHECK(sizeof(cfg) == 56);
    }

    cfg.struct_size = minimum;
    cfg.format = RIG_STREAM_FORMAT_PCM_U8;
    void *prefix = malloc(minimum);
    TEST_ASSERT(prefix != NULL);
    memcpy(prefix, &cfg, minimum);
    TEST_ASSERT(rig_stream_open(rig, prefix, &stream) == RIG_OK);
    free(prefix);
    unsigned int coarse = stream->stale_coarse_ms;
    unsigned int invalidate = stream->stale_invalidate_ms;
    size_t capacity = stream->ringbuf.capacity;
    int payload = rig_stream_get_max_payload(stream);
    TEST_CHECK(rig_stream_get_conversions(stream) == RIG_STREAM_CONV_FORMAT);
    rig_stream_close(rig, stream);

    cfg.buffer_bytes = 128;
    cfg.mtu = 576;
    cfg.time_stale_coarse_ms = 1;
    cfg.time_stale_invalidate_ms = 2;
    cfg.require_native = RIG_STREAM_CONV_ALL;
    TEST_ASSERT(rig_stream_open(rig, &cfg, &stream) == RIG_OK);
    TEST_CHECK(stream->stale_coarse_ms == coarse);
    TEST_CHECK(stream->stale_invalidate_ms == invalidate);
    TEST_CHECK(stream->ringbuf.capacity == capacity);
    TEST_CHECK(rig_stream_get_max_payload(stream) == payload);
    TEST_CHECK(stream->config.struct_size == sizeof(cfg));
    TEST_CHECK(stream->backend_config.require_native == 0);
    TEST_CHECK(stream->backend_config.mtu == 0);
    rig_stream_close(rig, stream);

    cfg.struct_size = offsetof(struct rig_stream_config, require_native);
    TEST_ASSERT(rig_stream_open(rig, &cfg, &stream) == RIG_OK);
    TEST_CHECK(rig_stream_get_max_payload(stream) == 496);
    TEST_CHECK(stream->stale_coarse_ms == 1);
    rig_stream_close(rig, stream);
    cfg.struct_size += sizeof(cfg.require_native);
    TEST_CHECK(rig_stream_open(rig, &cfg, &stream) == -RIG_ENAVAIL);

    /* A larger-than-known struct_size clamps to our sizeof (no over-read). */
    memset(&cfg, 0, sizeof(cfg));
    cfg.type = RIG_STREAM_TYPE_AUDIO_RX;
    cfg.format = RIG_STREAM_FORMAT_PCM_S16;
    cfg.sample_rate = 48000;
    cfg.channels = 1;
    cfg.struct_size = sizeof(cfg) + 64;
    stream = NULL;
    TEST_CHECK(rig_stream_open(rig, &cfg, &stream) == RIG_OK);

    if (stream)
    {
        rig_stream_close(rig, stream);
    }

    teardown_rig(rig);
}


/* A transport that negotiates one geometry for a whole connection cannot say
 * so through rig_caps: that is per model and shared by every rig using it.
 * stream_set_session_caps() publishes the session's truth per rig, and the
 * model declaration must come through it byte for byte -- it is what
 * dump_caps reports, and writing it would corrupt every other rig of the
 * model for the life of the process. */
void test_session_caps_narrow_only_the_served_view(void)
{
    struct rig_stream_caps declaration[3];
    struct rig_stream_caps session[1];
    const struct rig_stream_caps *served;
    RIG *rig = setup_rig(&stub_caps_with_stream);

    TEST_ASSERT(rig != NULL);

    /* Snapshot the model declaration to prove nothing writes to it. */
    memcpy(declaration, stub_stream_caps, sizeof(declaration));

    /* The model offers 8000 and 48000, mono and stereo, audio and I/Q. This
     * session carries one geometry, and no I/Q at all. */
    memset(session, 0, sizeof(session));
    session[0].type = RIG_STREAM_TYPE_AUDIO_RX;
    session[0].formats = RIG_STREAM_FORMAT_PCM_S16;
    session[0].sample_rates[0] = 48000;
    session[0].channels[0] = 1;
    session[0].max_streams = 1;

    TEST_CHECK(stream_set_session_caps(rig, session, 1) == RIG_OK);

    /* Served view is the session alone: the I/Q entry the session cannot
     * carry is gone, not merely narrowed. */
    TEST_CHECK(rig_stream_caps_count(rig) == 1);
    TEST_MSG("served %d entries, expected 1", rig_stream_caps_count(rig));
    served = rig_stream_caps_at(rig, 0);
    TEST_ASSERT(served != NULL);
    TEST_CHECK(served->type == RIG_STREAM_TYPE_AUDIO_RX);

    /* Native is the session's hardware truth. */
    TEST_CHECK(served->native_sample_rates[0] == 48000);
    TEST_CHECK(served->native_sample_rates[1] == 0);
    TEST_CHECK(served->native_channels[0] == 1);
    TEST_CHECK(served->native_channels[1] == 0);

    /* Effective widens over the session truth exactly as it would over a
     * model declaration -- mono audio upmixes to stereo, and with the
     * resampler built in the rate list grows around the session's native
     * rate (bounded by it). The model's 8000 stays reachable only as a
     * conversion of the session's 48000, never as native; without the
     * resampler the effective rates are the session rates alone. */
    TEST_CHECK(served->channels[0] == 1 && served->channels[1] == 2);
    TEST_CHECK(rate_in_list(served->sample_rates, 48000));
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(rate_in_list(served->sample_rates, 8000));
#else
    TEST_CHECK(served->sample_rates[0] == 48000);
    TEST_CHECK(served->sample_rates[1] == 0);
    TEST_MSG("served rate[1]=%d, expected none", served->sample_rates[1]);
#endif

    /* Session caps gate the OPEN path too, not just discovery: the
     * session's own geometry opens, and the model-declared I/Q type the
     * session removed is refused — rig_stream_open resolves against the
     * same source the served view derives from. */
    {
        struct rig_stream_config *cfg = rig_stream_config_alloc();
        rig_stream_t *stream = NULL;

        TEST_ASSERT(cfg != NULL);
        cfg->type = RIG_STREAM_TYPE_AUDIO_RX;
        cfg->format = RIG_STREAM_FORMAT_PCM_S16;
        cfg->sample_rate = 48000;
        cfg->channels = 1;

        int ret = rig_stream_open(rig, cfg, &stream);
        TEST_CHECK(ret == RIG_OK);
        TEST_MSG("session-native open returned %d", ret);

        if (ret == RIG_OK)
        {
            rig_stream_close(rig, stream);
        }

        cfg->type = RIG_STREAM_TYPE_IQ_RX;
        cfg->format = RIG_STREAM_FORMAT_IQ_CS16;
        cfg->sample_rate = 48000;
        stream = NULL;
        ret = rig_stream_open(rig, cfg, &stream);
        TEST_CHECK(ret != RIG_OK);
        TEST_MSG("session-removed I/Q open: got %d, expected failure", ret);
        rig_stream_config_free(cfg);
    }

    /* The model declaration came through untouched, array and pointer. */
    TEST_CHECK(memcmp(declaration, stub_stream_caps, sizeof(declaration)) == 0);
    TEST_CHECK(rig->caps->stream_caps == stub_stream_caps);

    /* Clearing restores the model view. */
    TEST_CHECK(stream_set_session_caps(rig, NULL, 0) == RIG_OK);
    TEST_CHECK(rig_stream_caps_count(rig) == 2);
    served = rig_stream_caps_at(rig, 0);
    TEST_ASSERT(served != NULL);
    TEST_CHECK(served->native_sample_rates[0] == 8000);

    /* Publish once more and leave it published, so teardown has an allocation
     * to release rather than a NULL. */
    TEST_CHECK(stream_set_session_caps(rig, session, 1) == RIG_OK);
    TEST_CHECK(rig_stream_caps_count(rig) == 1);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_ASSERT(STATE(rig)->stream_state == NULL);
    TEST_CHECK(stream_set_session_caps(rig, session, 0) == RIG_OK);
    TEST_CHECK(STATE(rig)->stream_state == NULL);
    rig_cleanup(rig);
}

static const struct rig_stream_caps stub_tx_conv_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_TX,
        .formats = RIG_STREAM_FORMAT_PCM_S16,
        .sample_rates = { 48000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    },
    { 0 }
};

struct tx_drain_hook
{
    HAMLIB_ATOMIC int calls;
    HAMLIB_ATOMIC int hold_first;
    HAMLIB_ATOMIC int last_timeout;
    int fail_first;
};

static int stub_tx_stream_drain(RIG *rig, struct rig_stream *stream,
                                int timeout_ms)
{
    (void)rig;
    struct tx_drain_hook *hook = stream->backend_priv;
    hook->last_timeout = timeout_ms;
    int call = ++hook->calls;

    if (call == 1)
    {
        int64_t deadline = api_now_ms() + 5000;

        while (hook->hold_first && api_now_ms() < deadline)
        {
            usleep(1000);
        }

        if (hook->hold_first)
        {
            return -RIG_EINTERNAL;
        }

        if (hook->fail_first)
        {
            return -RIG_ETIMEOUT;
        }
    }

    return stream_ringbuf_available(&stream->ringbuf) == 0
           ? RIG_OK : -RIG_ETIMEOUT;
}

static RIG *setup_tx_conv_rig(int with_drain_hook, struct rig_caps *caps_out)
{
    *caps_out = stub_caps_with_stream;
    caps_out->model_name = "Stub TX Conv";
    caps_out->stream_caps = stub_tx_conv_stream_caps;
    caps_out->stream_drain = with_drain_hook ? stub_tx_stream_drain : NULL;
    return setup_rig(caps_out);
}

static rig_stream_t *open_test_tx(RIG *rig, rig_stream_format_t format,
                                  int rate, size_t buffer_bytes)
{
    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = format;
    cfg->channels = 1;
    cfg->sample_rate = rate;
    cfg->buffer_bytes = buffer_bytes;
    rig_stream_t *tx = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &tx) == RIG_OK);
    rig_stream_config_free(cfg);
    return tx;
}

static int validation_writer_calls;

static int validation_stream_write(RIG *rig, struct rig_stream *stream,
                                    const void *buffer, size_t size,
                                    size_t *written, int timeout,
                                    const struct rig_stream_write_info *info)
{
    (void)rig; (void)stream; (void)buffer; (void)timeout; (void)info;
    ++validation_writer_calls;
    *written = size;
    return RIG_OK;
}

static void test_write_validation_before_admission(void)
{
    for (int custom = 0; custom <= 1; ++custom)
    {
        TEST_CASE_("custom writer %d", custom);
        struct rig_caps caps;
        RIG *rig = setup_tx_conv_rig(0, &caps);
        TEST_ASSERT(rig != NULL);
        rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 48000, 8192);
        caps.stream_write = custom ? validation_stream_write : NULL;
        validation_writer_calls = 0;
        tx->caps_flags |= RIG_STREAM_CAP_TIMED_TX_COARSE;
        tx->tx_horizon_ms = 30000;
        int16_t input[2] = { 1, 2 };
        size_t written = 99;
        struct rig_stream_write_info info = { .time_valid = 1,
                                             .seconds = INT64_MAX };
        TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                    0, &info) == -RIG_EINVAL);
        TEST_CHECK(written == 0 && validation_writer_calls == 0);
        TEST_CHECK(tx->tx_target_count == 0);
        info.seconds = 0;
        info.picoseconds = UINT64_MAX;
        TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                    0, &info) == -RIG_EINVAL);
        TEST_CHECK(written == 0 && validation_writer_calls == 0);
        info = (struct rig_stream_write_info){ .flags = RIG_STREAM_TIME_FLAG_SOB };
        TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                     0, &info) == RIG_OK);
        TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
        int calls = validation_writer_calls;
        int targets = tx->tx_target_count;
        info.flags = RIG_STREAM_TIME_FLAG_EOB | 0x80;
        TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                    0, &info) == -RIG_EINVAL);
        TEST_CHECK(written == 0 && validation_writer_calls == calls);
        TEST_CHECK(tx->tx_burst_open && tx->tx_target_count == targets);
        info.flags = RIG_STREAM_TIME_FLAG_EOB;
        TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                     0, &info) == RIG_OK);
        TEST_CHECK(written == sizeof(input) && !tx->tx_burst_open);
        info.flags = 0x80;
        calls = validation_writer_calls;
        targets = tx->tx_target_count;
        TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                    0, &info) == -RIG_EINVAL);
        TEST_CHECK(written == 0 && validation_writer_calls == calls);
        TEST_CHECK(!tx->tx_burst_open && tx->tx_target_count == targets);
        TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);
        info = (struct rig_stream_write_info){ .time_valid = 1,
                                              .seconds = INT64_MIN };
        TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                    0, &info) == RIG_OK);
        TEST_CHECK(written == sizeof(input));
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        teardown_rig(rig);
    }
}


struct tx_wait_call
{
    rig_stream_t *stream;
    HAMLIB_ATOMIC int entered;
    HAMLIB_ATOMIC int done;
    enum stream_tx_wait_result result;
};

static void *wait_for_tx_work(void *arg)
{
    struct tx_wait_call *call = arg;
    pthread_mutex_lock(&call->stream->ringbuf.lock);
    call->entered = 1;
    call->result = stream_tx_wait_locked(call->stream, 2, 1, -1);
    pthread_mutex_unlock(&call->stream->ringbuf.lock);
    call->done = 1;
    return NULL;
}

static void test_tx_wait_wakes_on_pause_target_or_failure(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);
    const enum stream_tx_wait_result events[] =
    {
        STREAM_TX_PAUSED, STREAM_TX_TARGET, STREAM_TX_STOPPED
    };

    for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++)
    {
        rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 48000, 32);
        struct tx_wait_call call = { .stream = tx };
        pthread_t worker;
        TEST_ASSERT(pthread_create(&worker, NULL, wait_for_tx_work, &call) == 0);

        /* All producers need the lock held until the waiter parks. */
        int64_t deadline = api_now_ms() + 5000;

        while (!call.entered && api_now_ms() < deadline) { usleep(1000); }

        TEST_CHECK(call.entered);

        if (events[i] == STREAM_TX_PAUSED)
        {
            TEST_CHECK(rig_stream_pause(rig, tx) == RIG_OK);
        }
        else if (events[i] == STREAM_TX_STOPPED)
        {
            stream_mark_failed(tx, RIG_COMM_REASON_LINK_TIMEOUT);
        }
        else
        {
            struct rig_stream_write_info info = { 0 };
            info.flags = RIG_STREAM_TIME_FLAG_EOB;
            size_t written = 0;
            int16_t sample = 0;
            TEST_CHECK(rig_stream_write(rig, tx, &sample, 0, &written, 0,
                                        &info) == RIG_OK);
        }

        deadline = api_now_ms() + 5000;

        while (!call.done && api_now_ms() < deadline) { usleep(1000); }

        if (!TEST_CHECK_(call.done, "TX wait did not wake for event %d",
                         (int)events[i]))
        {
            pthread_mutex_lock(&tx->ringbuf.lock);
            tx->ringbuf.failed = 1;
            pthread_cond_broadcast(&tx->ringbuf.data_available);
            pthread_mutex_unlock(&tx->ringbuf.lock);
        }

        pthread_join(worker, NULL);
        TEST_CHECK(call.result == events[i]);
        rig_stream_close(rig, tx);
    }

    teardown_rig(rig);
}

static void test_tx_format_drain_keeps_writes_open(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_F32, 48000, 32);
    TEST_ASSERT(rig_stream_get_conversions(tx) == RIG_STREAM_CONV_FORMAT);
    float sample = 0.5f;
    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 2 * sizeof(int16_t));
    /* Without a rate converter there is no segment fence. The negative
     * timeout must still wait for the ring and be interruptible by close. */
    check_close_releases_drain(rig, tx);

    tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 48000, 32);
    int16_t native = 123;
    TEST_ASSERT(rig_stream_write(rig, tx, &native, sizeof(native), &written,
                                 0, NULL) == RIG_OK);
    check_close_releases_drain(rig, tx);
    teardown_rig(rig);
}

#ifdef HAVE_SAMPLERATE
static void test_tx_conv_drain_minimum_frame(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 1);
    int16_t sample = 12000;
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                 0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));
    TEST_CHECK(stream_conv_pending_frames(tx->conv) == 0);
    TEST_CHECK(tx->ringbuf.refill == NULL);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);
    TEST_CHECK(stream_drain_passive(rig, tx, 0) == RIG_OK);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);
    int16_t output[4];
    size_t bytes = 0;

    while (bytes < sizeof(output))
    {
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
        size_t n = stream_ringbuf_read(&tx->ringbuf, (uint8_t *)output + bytes,
                                       sizeof(output) - bytes, 0);

        if (!TEST_CHECK(n > 0 && n % sizeof(int16_t) == 0))
        {
            break;
        }

        bytes += n;
    }

    TEST_CHECK(bytes == sizeof(output));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static void test_tx_conv_drain_overlapping_calls(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(1, &caps);
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 32);
    struct tx_drain_hook hook = { .hold_first = 1 };
    tx->backend_priv = &hook;
    int16_t sample = 12000;
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                 0, NULL) == RIG_OK);
    struct drain_call drain = { .rig = rig, .stream = tx };
    pthread_t drainer;
    TEST_ASSERT(pthread_create(&drainer, NULL, blocking_drain, &drain) == 0);
    int64_t deadline = api_now_ms() + 5000;

    while (!hook.calls && api_now_ms() < deadline)
    {
        usleep(1000);
    }

    if (TEST_CHECK(hook.calls == 1))
    {
        int16_t output[4];
        TEST_CHECK(stream_ringbuf_read(&tx->ringbuf, output, sizeof(output), 0)
                   == sizeof(output));
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
        TEST_CHECK(rig_stream_drain(rig, tx, 5) == -RIG_ETIMEOUT);
        TEST_CHECK(hook.calls == 1);
        TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                    0, NULL) == -RIG_EINVAL);
        TEST_CHECK(written == 0);

        struct rig_stream_write_info info =
        {
            .flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB,
        };
        TEST_CHECK(rig_stream_mute(rig, tx) == RIG_OK);
        TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                    0, &info) == RIG_OK);
        TEST_CHECK(written == sizeof(sample));
        TEST_CHECK(!drain.done);
        TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);
        struct rig_stream_tx_target target;
        TEST_CHECK(rig_stream_pop_tx_target(tx, UINT64_MAX, &target) == 0);
        TEST_CHECK(rig_stream_unmute(rig, tx) == RIG_OK);
    }

    hook.hold_first = 0;
    pthread_join(drainer, NULL);
    TEST_CHECK(drain.result == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));
    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static size_t drain_ring_into(struct rig_stream_ringbuf *rb,
                              unsigned char *dst, size_t cap,
                              size_t *offset, size_t max_chunk)
{
    size_t total = 0;

    while (*offset < cap)
    {
        size_t avail = stream_ringbuf_available(rb);

        if (avail == 0)
        {
            break;
        }

        size_t want = avail;

        if (max_chunk > 0 && want > max_chunk)
        {
            want = max_chunk;
        }

        if (want > cap - *offset)
        {
            want = cap - *offset;
        }

        size_t n = stream_ringbuf_read(rb, dst + *offset, want, 0);

        if (n == 0)
        {
            break;
        }

        *offset += n;
        total += n;

        if (max_chunk > 0)
        {
            break;
        }
    }

    return total;
}

static void test_tx_conv_drain_flushes_tail_and_resets(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 16384);
    TEST_ASSERT(tx != NULL && tx->conv != NULL);

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 16000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));

    /* Before drain, the resampler holds its filter tail inside stream->conv. */
    size_t before_drain = stream_ringbuf_available(&tx->ringbuf);
    TEST_CHECK(before_drain < 4800 * sizeof(int16_t));

    /* Zero-timeout drain flushes the tail into the ring without sleeping,
     * then reports timeout because the ring still has unread samples. */
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 4800 * sizeof(int16_t));

    /* Writes remain rejected until drain returns RIG_OK. */
    written = 99;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &written,
                                0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);

    int16_t seg1[4800];
    size_t seg1_bytes = 0;
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg1, sizeof(seg1),
                    &seg1_bytes, 0);
    TEST_CHECK(seg1_bytes == sizeof(seg1));
    TEST_CHECK(seg1[4795] > 14000);
    TEST_CHECK(seg1[4799] > 0);

    /* Retry drain: ring is empty and no duplicate tail is emitted. */
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);

    /* Second transmission starts with a clean resampler and matches segment 1. */
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);

    int16_t seg2[4800];
    size_t seg2_bytes = 0;
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg2, sizeof(seg2),
                    &seg2_bytes, 0);
    TEST_CHECK(seg2_bytes == sizeof(seg2));
    TEST_CHECK(memcmp(seg1, seg2, sizeof(seg1)) == 0);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static void test_tx_conv_drain_backpressure_preserves_unread(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = (int16_t)((i % 64) * 300 - 9600);
    }

    /* Capture unconstrained reference output first. */
    rig_stream_t *ref_tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000,
                                        16384);
    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, ref_tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, ref_tx, 0) == -RIG_ETIMEOUT);

    int16_t ref_out[4800];
    size_t ref_bytes = 0;
    drain_ring_into(&ref_tx->ringbuf, (unsigned char *)ref_out, sizeof(ref_out),
                    &ref_bytes, 0);
    TEST_CHECK(ref_bytes == sizeof(ref_out));
    TEST_CHECK(rig_stream_drain(rig, ref_tx, 0) == RIG_OK);
    rig_stream_close(rig, ref_tx);

    /* Now use a 4096-byte ring and leave it nearly full when drain begins. */
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 4096);
    TEST_ASSERT(tx->ringbuf.capacity == 4096);

    int16_t bp_out[4800];
    size_t bp_bytes = 0;

    for (size_t off = 0; off < 1200; off += 200)
    {
        /* Keep enough headroom for each 200-sample (~1600-byte) write so
         * ordinary writes never overrun, while leaving the ring almost full
         * on the final chunk. */
        while (stream_ringbuf_available(&tx->ringbuf) > 2048)
        {
            drain_ring_into(&tx->ringbuf, (unsigned char *)bp_out,
                            sizeof(bp_out), &bp_bytes, 256);
        }

        TEST_CHECK(rig_stream_write(rig, tx, input + off,
                                    200 * sizeof(int16_t), &written,
                                    0, NULL) == RIG_OK);
        TEST_CHECK(written == 200 * sizeof(int16_t));
    }

    TEST_CHECK(tx->ringbuf.overrun_count == 0);

    /* Drain with 0 timeout while reading in 32-byte slices between retries
     * until drain succeeds. */
    int ret = -RIG_ETIMEOUT;

    for (int tries = 0; tries < 500 && ret == -RIG_ETIMEOUT; tries++)
    {
        ret = rig_stream_drain(rig, tx, 0);

        if (ret == -RIG_ETIMEOUT)
        {
            /* Writes must stay rejected across every timeout retry. */
            size_t rej = 1;
            TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &rej,
                                        0, NULL) == -RIG_EINVAL);
            TEST_CHECK(rej == 0);
            drain_ring_into(&tx->ringbuf, (unsigned char *)bp_out,
                            sizeof(bp_out), &bp_bytes, 32);
        }
    }

    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(tx->ringbuf.overrun_count == 0);
    TEST_CHECK(bp_bytes == ref_bytes);

    if (bp_bytes == ref_bytes)
    {
        TEST_CHECK(memcmp(bp_out, ref_out, ref_bytes) == 0);
    }

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static void test_tx_conv_drain_full_ring_no_overwrite(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 2048);
    TEST_ASSERT(tx->ringbuf.capacity == 2048);

    /* Write 256 samples (1024 output samples = 2048 bytes exact capacity).
     * Before finish, the filter holds its tail, leaving free space in the ring;
     * fill the remaining room with a sentinel so the ring is 100% full before
     * drain starts, forcing stream_conv_finish() to hit backpressure immediately. */
    int16_t input[256];

    for (size_t i = 0; i < 256; i++)
    {
        input[i] = 12000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));

    size_t pre_bytes = stream_ringbuf_available(&tx->ringbuf);
    TEST_ASSERT(pre_bytes > 0 && pre_bytes < 2048);

    size_t pad_bytes = 2048 - pre_bytes;
    uint8_t pad[2048];
    memset(pad, 0x3A, pad_bytes);
    TEST_CHECK(stream_ringbuf_write_bounded(&tx->ringbuf, pad, pad_bytes,
                                            sizeof(int16_t)) == pad_bytes);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 2048);

    /* Ring is 100% full: drain(0) must time out without overwriting anything. */
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(tx->ringbuf.overrun_count == 0);
    TEST_CHECK(stream_conv_is_finishing(tx->conv));

    /* Drain out the pre-drain audio and sentinel, then finish the retained tail. */
    uint8_t captured[4096];
    size_t cap_len = 0;
    int ret = -RIG_ETIMEOUT;

    for (int tries = 0; tries < 200 && ret == -RIG_ETIMEOUT; tries++)
    {
        drain_ring_into(&tx->ringbuf, captured, sizeof(captured), &cap_len, 64);
        ret = rig_stream_drain(rig, tx, 0);
    }

    TEST_CHECK(ret == RIG_OK);
    TEST_CHECK(tx->ringbuf.overrun_count == 0);
    TEST_CHECK(cap_len == 2048 + pad_bytes);
    /* Verify the sentinel bytes remained intact right after pre_bytes. */
    TEST_CHECK(memcmp(captured + pre_bytes, pad, pad_bytes) == 0);

    /* Verify the flushed tail arrived intact right after the sentinel. */
    int16_t tail_mid = 0;
    int16_t tail_last = 0;
    memcpy(&tail_mid, captured + cap_len - 5 * sizeof(int16_t),
           sizeof(int16_t));
    memcpy(&tail_last, captured + cap_len - sizeof(int16_t), sizeof(int16_t));
    TEST_CHECK(tail_mid > 10000);
    TEST_CHECK(tail_last > 0);

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static void test_tx_conv_drain_backend_timeout_retry(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(1, &caps);
    TEST_ASSERT(rig != NULL);

    struct tx_drain_hook hook = { .fail_first = 1 };
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 16384);
    tx->backend_priv = &hook;

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 16000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));

    /* First drain finishes the converter (state == FINISHED), passes remaining
     * budget to the backend hook, and the backend times out. */
    TEST_CHECK(rig_stream_drain(rig, tx, 50) == -RIG_ETIMEOUT);
    TEST_CHECK(hook.calls == 1);
    TEST_CHECK(hook.last_timeout >= 0 && hook.last_timeout <= 50);
    TEST_CHECK(!stream_conv_is_finishing(tx->conv));
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 4800 * sizeof(int16_t));

    /* Even though the converter already reached FINISHED, drain has not
     * succeeded yet: a new write must still be rejected. */
    written = 42;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &written,
                                0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);

    int16_t seg1[4800];
    size_t seg1_bytes = 0;
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg1, sizeof(seg1),
                    &seg1_bytes, 0);
    TEST_CHECK(seg1_bytes == sizeof(seg1));

    /* Retry drain: no duplicate tail is emitted and backend succeeds. */
    TEST_CHECK(rig_stream_drain(rig, tx, 50) == RIG_OK);
    TEST_CHECK(hook.calls == 2);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);

    /* Now a second segment is accepted and reproduces segment 1 cleanly. */
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);

    int16_t seg2[4800];
    size_t seg2_bytes = 0;
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg2, sizeof(seg2),
                    &seg2_bytes, 0);
    TEST_CHECK(seg2_bytes == sizeof(seg2));
    TEST_CHECK(memcmp(seg1, seg2, sizeof(seg1)) == 0);
    /* An indefinite drain outlasts the first timeout of a bounded backend. */
    hook.calls = 0;
    TEST_CHECK(rig_stream_drain(rig, tx, -1) == RIG_OK);
    TEST_CHECK(hook.calls == 2);
    TEST_CHECK(hook.last_timeout > 0);

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

static void test_tx_conv_drain_close_and_failed(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 2048);

    int16_t input[256];
    memset(input, 0, sizeof(input));
    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    stream_mark_failed(tx, RIG_COMM_REASON_LINK_TIMEOUT);
    TEST_CHECK(rig_stream_drain(rig, tx, 500) == -RIG_EIO);
    rig_stream_close(rig, tx);

    /* Leave no space for the resampler tail while close interrupts drain. */
    tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 2048);
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == RIG_OK);
    size_t pad_bytes = 2048 - stream_ringbuf_available(&tx->ringbuf);
    uint8_t pad[2048];
    memset(pad, 0, pad_bytes);
    TEST_CHECK(stream_ringbuf_write_bounded(&tx->ringbuf, pad, pad_bytes,
                                            sizeof(int16_t)) == pad_bytes);

    check_close_releases_drain(rig, tx);

    teardown_rig(rig);
}

static void test_resampled_tx_eob_waits_for_filter_tail(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(1, &caps);
    TEST_ASSERT(rig != NULL);

    /* Case 1: back-to-back SOB|EOB bursts flush the full filter tail without
     * calling drain and bind EOB at the exact post-tail sample index. */
    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 16384);
    TEST_ASSERT(tx != NULL && (tx->conversions & RIG_STREAM_CONV_RATE));

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 16000;
    }

    size_t written = 0;
    struct rig_stream_write_info info = { 0 };
    info.flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, &info) == RIG_OK);
    TEST_ASSERT(written == sizeof(input));
    TEST_CHECK(rig_stream_get_samples_written(tx) == 4800);

    int16_t seg1[4800], seg2[4800];
    size_t seg1_bytes = 0, seg2_bytes = 0;
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg1, sizeof(seg1),
                    &seg1_bytes, 0);
    TEST_CHECK(seg1_bytes == sizeof(seg1));
    TEST_CHECK(seg1[4795] > 14000);

    struct rig_stream_tx_target target;
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 0, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_SOB && target.sample_index == 0);
    TEST_CHECK(rig_stream_pop_tx_target(tx, 4799, &target) == 0);
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 4800, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB && target.sample_index == 4800);

    /* A second burst immediately resets the resampler and matches burst 1. */
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, &info) == RIG_OK);
    TEST_ASSERT(written == sizeof(input));
    TEST_CHECK(rig_stream_get_samples_written(tx) == 9600);
    drain_ring_into(&tx->ringbuf, (unsigned char *)seg2, sizeof(seg2),
                    &seg2_bytes, 0);
    TEST_CHECK(seg2_bytes == sizeof(seg2));
    TEST_CHECK(memcmp(seg1, seg2, sizeof(seg1)) == 0);
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 4800, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_SOB && target.sample_index == 4800);
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 9600, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB && target.sample_index == 9600);
    rig_stream_close(rig, tx);

    /* Case 2: full ring forces backpressure on EOB; consumer reads refill the
     * tail, hold EOB and a following SOB unbound until completion, and reset
     * discards any retained tail cleanly. */
    tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 8192);
    TEST_ASSERT(tx != NULL && (tx->conversions & RIG_STREAM_CONV_RATE));

    struct tx_drain_hook hook = { 0 };
    tx->backend_priv = &hook;
    /* End plain audio explicitly before scheduling the next burst. */
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, NULL) == RIG_OK);
    TEST_ASSERT(written == sizeof(input));
    TEST_CHECK(rig_stream_get_samples_written(tx) < 4800);
    memset(&info, 0, sizeof(info));
    info.flags = RIG_STREAM_TIME_FLAG_EOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, 0, &written, 0, &info) == RIG_OK);
    TEST_CHECK(written == 0);
    TEST_CHECK(tx->ringbuf.refill != NULL);

    /* A zero-length SOB marker can queue behind the sealing EOB, while a
     * non-empty write waits for the previous burst's tail to finish. */
    info.flags = RIG_STREAM_TIME_FLAG_SOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, 0, &written, 0, &info) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &written,
                                0, NULL) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);

    /* A passive drain must leave a sealed tail with the converter until
     * the consumer makes room, even with a backend drain hook. */
    TEST_CHECK(stream_drain_passive(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(hook.calls == 0);
    TEST_CHECK(rig_stream_pop_tx_target(tx, UINT64_MAX, &target) == 0);

    int16_t out[256];
    size_t received;

    while ((received = stream_ringbuf_read(&tx->ringbuf, out, sizeof(out), 0)) > 0)
    {
        /* Consumer reads drive rb->refill until the tail finishes. */
    }

    TEST_CHECK(tx->ringbuf.refill == NULL);
    TEST_CHECK(rig_stream_get_samples_written(tx) == 4800);
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 4800, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB && target.sample_index == 4800);
    TEST_ASSERT(rig_stream_pop_tx_target(tx, 4800, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_SOB && target.sample_index == 4800);
    TEST_CHECK(stream_drain_passive(rig, tx, 0) == RIG_OK);
    TEST_CHECK(hook.calls == 1);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);

    /* A poll fences writes even when the retained tail prevents the
     * drain from acquiring the converter. Reset discards the tail. */
    info.flags = RIG_STREAM_TIME_FLAG_EOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, &info) == RIG_OK);
    TEST_ASSERT(tx->ringbuf.refill != NULL);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &written,
                                0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    stream_ringbuf_reset(&tx->ringbuf);
    TEST_CHECK(tx->ringbuf.refill == NULL);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(int16_t));

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

struct blocked_tx_write_args
{
    RIG *rig;
    rig_stream_t *tx;
    const void *buf;
    size_t len;
    int timeout_ms;
    struct rig_stream_write_info info;
    int ret;
    size_t written;
};

static void *blocked_tx_write_worker(void *arg)
{
    struct blocked_tx_write_args *a = arg;

    a->ret = rig_stream_write(a->rig, a->tx, a->buf, a->len, &a->written,
                              a->timeout_ms, &a->info);
    return NULL;
}

static int observe_tx_pcm_wait(enum rig_debug_level_e level,
                                      rig_ptr_t arg, const char *format,
                                      va_list args)
{
    (void)level;
    (void)args;
    HAMLIB_ATOMIC int *waiting = arg;

    if (strcmp(format, "%s: waiting for PCM admission\n") == 0)
    {
        *waiting = 1;
    }

    return 0;
}

static void start_blocked_tx_write(pthread_t *wtid,
                                   struct blocked_tx_write_args *wargs,
                                   HAMLIB_ATOMIC int *waiting)
{
    *waiting = 0;
    TEST_ASSERT(pthread_create(wtid, NULL, blocked_tx_write_worker,
                               wargs) == 0);

    int64_t wait_deadline = api_now_ms() + 2000;

    while (!*waiting && api_now_ms() < wait_deadline)
    {
        usleep(1000);
    }

    TEST_CHECK_(*waiting, "writer never waited for PCM admission");
}

static void test_tx_conv_muted_write_keeps_pacing(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(1, &caps);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000, 8192);
    struct tx_drain_hook hook = { .fail_first = 1 };
    tx->backend_priv = &hook;

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 10000;
    }

    /* Case 1: muted writes remain accepted for pacing while drain is fenced. */
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(int16_t) * 256,
                                 &written, 0, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    size_t queued_before = stream_ringbuf_available(&tx->ringbuf);

    TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
    written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t) * 64,
                                &written, 0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(int16_t) * 64);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == queued_before);

    TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);
    written = 42;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t) * 64,
                                &written, 0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);

    uint8_t sink[1200 * 4 * sizeof(int16_t)];
    size_t drained = 0;
    drain_ring_into(&tx->ringbuf, sink, sizeof(sink), &drained, 0);
    TEST_CHECK(rig_stream_drain(rig, tx, 50) == RIG_OK);

    /* Case 2: muted writes also bypass converter refill backpressure after EOB. */
    struct rig_stream_write_info info = { 0 };
    info.flags = RIG_STREAM_TIME_FLAG_EOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, &info) == RIG_OK);
    TEST_ASSERT(tx->ringbuf.refill != NULL);

    TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
    written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t) * 64,
                                &written, 0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(int16_t) * 64);

    TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);
    written = 42;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(int16_t) * 64,
                                &written, 0, NULL) == -RIG_ETIMEOUT);
    TEST_CHECK(written == 0);

    /* Case 3: a write that enters unmuted and blocks behind rb->refill must
     * still discard its audio and markers if muted before admission. */
    int targets_before_blocked = tx->tx_target_count;
    struct blocked_tx_write_args wargs;
    memset(&wargs, 0, sizeof(wargs));
    wargs.rig = rig;
    wargs.tx = tx;
    wargs.buf = input;
    wargs.len = sizeof(int16_t) * 256;
    wargs.timeout_ms = 5000;
    wargs.info.flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB;
    HAMLIB_ATOMIC int waiting = 0;
    enum rig_debug_level_e old_debug;
    rig_get_debug(&old_debug);
    vprintf_cb_t old_callback = rig_set_debug_callback(observe_tx_pcm_wait,
        &waiting);
    rig_set_debug(RIG_DEBUG_TRACE);

    pthread_t wtid;
    start_blocked_tx_write(&wtid, &wargs, &waiting);
    TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
    pthread_join(wtid, NULL);

    TEST_CHECK(wargs.ret == RIG_OK);
    TEST_CHECK(wargs.written == sizeof(int16_t) * 256);
    TEST_CHECK(tx->tx_target_count == targets_before_blocked);

    /* Finish draining the prior unmuted burst and confirm no samples from the
     * muted blocked write entered the ring (1200 * 48/12 + 256 * 48/12 = 5824). */
    drained = 0;
    drain_ring_into(&tx->ringbuf, sink, sizeof(sink), &drained, 0);
    TEST_CHECK(tx->ringbuf.refill == NULL);
    TEST_CHECK(rig_stream_get_samples_written(tx) == 5824);
    TEST_MSG("samples_written=%llu expected 5824",
             (unsigned long long)rig_stream_get_samples_written(tx));
    TEST_CHECK(tx->tx_target_count == targets_before_blocked);

    TEST_ASSERT(stream_ringbuf_available(&tx->ringbuf) == 0);

    /* A muted end waiting behind drain must stay silent after unmute. */
    TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);
    info.flags = RIG_STREAM_TIME_FLAG_SOB;
    TEST_ASSERT(rig_stream_write(rig, tx, input, 0, &written, 0, &info) == RIG_OK);
    hook.calls = 0;
    hook.fail_first = 0;
    hook.hold_first = 1;
    struct drain_call drain = { .rig = rig, .stream = tx };
    pthread_t drainer;
    TEST_ASSERT(pthread_create(&drainer, NULL, blocking_drain, &drain) == 0);
    int64_t wait_deadline = api_now_ms() + 2000;

    while (!hook.calls && api_now_ms() < wait_deadline)
    {
        usleep(1000);
    }

    TEST_ASSERT(hook.calls == 1);
    TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
    start_blocked_tx_write(&wtid, &wargs, &waiting);
    TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);
    hook.hold_first = 0;
    pthread_join(drainer, NULL);
    pthread_join(wtid, NULL);
    rig_set_debug(old_debug);
    rig_set_debug_callback(old_callback, NULL);
    TEST_CHECK(drain.result == RIG_OK);
    TEST_CHECK(wargs.ret == RIG_OK);
    TEST_CHECK(wargs.written == wargs.len);
    TEST_CHECK(rig_stream_get_samples_written(tx) == 5824);
    TEST_CHECK(tx->tx_target_count == targets_before_blocked + 2);
    TEST_CHECK(!tx->tx_burst_open);

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}

struct passive_drain_args
{
    RIG *rig;
    rig_stream_t *stream;
    int timeout_ms;
    int ret;
};

static void *passive_drain_worker(void *arg)
{
    struct passive_drain_args *a = arg;
    a->ret = stream_drain_passive(a->rig, a->stream, a->timeout_ms);
    return NULL;
}

static void test_passive_drain_does_not_block_resampled_eob(void)
{
    struct rig_caps caps;
    RIG *rig = setup_tx_conv_rig(0, &caps);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *tx = open_test_tx(rig, RIG_STREAM_FORMAT_PCM_S16, 12000,
                                    4096);
    TEST_ASSERT(tx != NULL);

    /* Fill the native ring and leave converted output retained on rb->refill
     * so a passive drain must wait without taking pcm_busy. */
    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 10000;
    }

    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, NULL) == RIG_OK);
    TEST_ASSERT(written > 0);
    TEST_ASSERT(tx->ringbuf.refill != NULL);

    struct passive_drain_args dargs = { rig, tx, 2000, -RIG_EINTERNAL };
    pthread_t dtid;
    TEST_ASSERT(pthread_create(&dtid, NULL, passive_drain_worker,
                               &dargs) == 0);

    struct rig_stream_state *ss = STATE(rig)->stream_state;
    int64_t deadline = api_now_ms() + 2000;
    int entered = 0;

    while (!entered && api_now_ms() < deadline)
    {
        pthread_mutex_lock(&ss->stream_mutex);
        entered = tx->in_use > 0;
        pthread_mutex_unlock(&ss->stream_mutex);

        if (!entered)
        {
            usleep(1000);
        }
    }

    TEST_ASSERT(entered);

    /* While passive drain waits on rb->refill, a zero-length EOB write with
     * timeout 0 must still succeed instead of starving on pcm_busy. */
    struct rig_stream_write_info eob = { 0 };
    eob.flags = RIG_STREAM_TIME_FLAG_EOB;
    size_t marker_written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, input, 0, &marker_written, 0,
                                &eob) == RIG_OK);
    TEST_CHECK(marker_written == 0);

    /* Consumer reads empty the ring and drive the sealed filter tail to
     * completion, letting passive drain succeed. */
    int16_t out[256];

    while (stream_ringbuf_read(&tx->ringbuf, out, sizeof(out), 0) > 0)
    {
    }

    pthread_join(dtid, NULL);
    TEST_CHECK(dargs.ret == RIG_OK);
    TEST_CHECK(tx->ringbuf.refill == NULL);

    struct rig_stream_tx_target target;
    TEST_ASSERT(rig_stream_pop_tx_target(tx, UINT64_MAX, &target) == 1);
    TEST_CHECK(target.flags == RIG_STREAM_TIME_FLAG_EOB);
    TEST_CHECK(target.sample_index == rig_stream_get_samples_written(tx));

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}
#endif

struct test_tx_prepare_state
{
    int allow;
    int calls;
};

static int test_tx_prepare_cb(struct rig_stream *stream, int timeout_ms,
                              const struct rig_stream_write_info *info)
{
    (void)timeout_ms;
    (void)info;
    struct test_tx_prepare_state *st = stream->backend_priv;
    st->calls++;
    return st->allow ? RIG_OK : -RIG_ERJCTED;
}

static void test_tx_write_prepare_hook(void)
{
    static const struct rig_stream_caps tx_prepare_caps[] =
    {
        {
            .type = RIG_STREAM_TYPE_AUDIO_TX,
            .formats = RIG_STREAM_FORMAT_PCM_S16,
            .sample_rates = { 48000, 0 },
            .channels = { 1, 0 },
            .max_streams = 1,
        },
        { 0 }
    };
    struct rig_caps caps = stub_caps_with_stream;
    caps.model_name = "Stub TX Prepare";
    caps.stream_caps = tx_prepare_caps;
    RIG *rig = setup_rig(&caps);
    TEST_ASSERT(rig != NULL);

    struct rig_stream_config *cfg = rig_stream_config_alloc();
    TEST_ASSERT(cfg != NULL);
    cfg->type = RIG_STREAM_TYPE_AUDIO_TX;
    cfg->format = RIG_STREAM_FORMAT_PCM_S16;
    cfg->channels = 1;
#ifdef HAVE_SAMPLERATE
    cfg->sample_rate = 12000;
#else
    cfg->sample_rate = 48000;
#endif
    cfg->buffer_bytes = 16384;
    rig_stream_t *tx = NULL;
    TEST_ASSERT(rig_stream_open(rig, cfg, &tx) == RIG_OK);
    rig_stream_config_free(cfg);

    struct test_tx_prepare_state st = { 0, 0 };
    tx->backend_priv = &st;
    tx->tx_write_prepare = test_tx_prepare_cb;

    int16_t input[1200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 1000;
    }

    size_t written = 99;
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input) - 1, &written,
                                0, NULL) == -RIG_EINVAL);
    TEST_CHECK(written == 0);
    TEST_CHECK(st.calls == 0);
    TEST_CHECK(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                0, NULL) == -RIG_ERJCTED);
    TEST_CHECK(written == 0);
    TEST_CHECK(st.calls == 1);
    TEST_CHECK(tx->ringbuf.write_total == 0);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);

    st.allow = 1;
#ifdef HAVE_SAMPLERATE
    size_t offset = 0;

    while (offset < sizeof(input))
    {
        TEST_ASSERT(rig_stream_write(rig, tx, (const uint8_t *)input + offset,
                                     sizeof(input) - offset, &written, 0, NULL) == RIG_OK);
        TEST_ASSERT(written > 0);
        offset += written;
    }

    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 4800 * sizeof(int16_t));
    int16_t out[4800];
    size_t got = 0;

    while (got < sizeof(out))
    {
        size_t n = stream_ringbuf_read(&tx->ringbuf, (uint8_t *)out + got,
                                       sizeof(out) - got, 0);

        if (n == 0) { break; }

        got += n;
    }

    TEST_CHECK(got == sizeof(out));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
#else
    TEST_ASSERT(rig_stream_write(rig, tx, input, sizeof(input), &written,
                                 0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(input));
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == sizeof(input));
    uint8_t sink[sizeof(input)];
    TEST_CHECK(stream_ringbuf_read(&tx->ringbuf, sink, sizeof(sink), 0) == sizeof(input));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
#endif

    rig_stream_close(rig, tx);
    teardown_rig(rig);
}


TEST_LIST =
{
    { "write_validation_before_admission", test_write_validation_before_admission },
    { "get_stream_caps_none",     test_get_stream_caps_none },
    { "stream_conf_tokens",       test_stream_conf_tokens },
    { "get_stream_caps",          test_get_stream_caps },
    { "caps_derived_formats",     test_caps_derived_formats },
    { "caps_derived_rates",       test_caps_derived_rates },
    { "stream_frame_geometry_limits", test_stream_frame_geometry_limits },
    { "stream_buffer_geometry_limits", test_stream_buffer_geometry_limits },
    { "rate_ratio_limits",        test_rate_ratio_limits },
    { "tx_rate_above_native",     test_tx_rate_above_native },
#ifdef HAVE_SAMPLERATE
    { "converted_tx_drain_and_cancel", test_converted_tx_drain_and_cancel },
#endif
    { "pcm_write_backpressure", test_pcm_write_backpressure },
    { "pcm_target_publication", test_pcm_target_publication },
    { "native_pcm_partial_write_and_drain", test_native_pcm_partial_write_and_drain },
    { "pcm_partial_progress_on_failure", test_pcm_partial_progress_on_failure },
    { "converted_target_follows_pending_output", test_converted_target_follows_pending_output },
    { "caps_derived_channels",    test_caps_derived_channels },
    { "channel_list_exact",       test_channel_list_exact },
    { "codec_format_native_only", test_codec_format_native_only },
    { "codec_frame_read_api",     test_codec_frame_read_api },
    { "codec_frame_write_api",    test_codec_frame_write_api },
    { "codec_frame_publication",  test_codec_frame_publication },
    { "caps_codec_only_not_widened", test_caps_codec_only_not_widened },
    { "caps_pre_open_raw",        test_caps_pre_open_raw },
    { "conversions_getter",       test_conversions_getter },
    { "require_native_channels_stage", test_require_native_channels_stage },
    { "config_alloc_free",        test_config_alloc_free },
    { "get_max_payload",          test_get_max_payload },
    { "open_null_config",         test_open_null_config },
    { "open_close",               test_open_close },
    { "default_buffer_from_rate", test_default_buffer_derived_from_rate },
    { "open_unsupported_format",      test_open_unsupported_format },
    { "open_unsupported_rate",        test_open_unsupported_rate },
    { "open_no_backend",          test_open_no_backend },
    { "close_null",               test_close_null },
    { "read_write_null_args",     test_read_write_null_args },
    { "read_write_ringbuf",       test_read_write_ringbuf },
    { "write_via_api",            test_write_via_api },
    { "overrun_underrun_counters", test_overrun_underrun_counters },
    { "gap_counter",              test_gap_counter },
    { "get_type_id",              test_get_type_id },
    { "per_type_namespace",       test_per_type_namespace },
    { "pause_resume",             test_pause_resume },
    { "pause_wakes_indefinite_reader", test_pause_wakes_indefinite_reader },
    { "pause_wakes_timed_reader_without_underrun", test_pause_wakes_timed_reader_without_underrun },
    { "pause_with_buffered_data_and_failure", test_pause_with_buffered_data_and_failure },
    { "pause_tx_keeps_ringbuf_unpaused", test_pause_tx_keeps_ringbuf_unpaused },
    { "mute_unmute",              test_mute_unmute },
    { "mute_sample_formats",      test_mute_sample_formats },
    { "flush",                    test_flush },
    { "set_buffer_size",          test_set_buffer_size },
    { "max_streams_enforced",     test_max_streams_enforced },
    { "buffer_duration_ms",       test_buffer_duration_ms },
    { "mute_while_paused",        test_mute_while_paused },
    { "default_buffer_size",      test_default_buffer_size },
    { "stream_ownership_and_direction", test_stream_ownership_and_direction },
    { "close_unknown_stream",     test_close_unknown_stream },
    { "close_error_releases_stream", test_close_error_releases_stream },
    { "close_wakes_blocked_reader", test_close_wakes_blocked_reader },
    { "close_wakes_blocked_codec_writer", test_close_wakes_blocked_codec_writer },
    { "failed_wakes_timed_reader", test_failed_wakes_timed_reader },
    { "failed_read_drains_then_eio", test_failed_read_drains_then_eio },
    { "closing_wins_over_failed", test_closing_wins_over_failed },
    { "failed_tx_write_and_status", test_failed_tx_write_and_status },
    { "fill_gap_scaled_under_rate_conversion", test_fill_gap_scaled_under_rate_conversion },
    { "failed_codec_read_drains_then_eio", test_failed_codec_read_drains_then_eio },
    { "close_waits_for_inflight_call", test_close_waits_for_inflight_call },
    { "rx_drain_close", test_rx_drain_close },
    { "cancel_runs_on_close_before_inflight_drain", test_cancel_runs_on_close_before_inflight_drain },
    { "cancel_runs_once_on_failure_before_close", test_cancel_runs_once_on_failure_before_close },
    { "read_block_forever_until_close", test_read_block_forever_until_close },
    { "caps_struct_layout",       test_caps_struct_layout },
    { "struct_size_gate",         test_struct_size_gate },
    /* Metadata */
    { "get_latest_metadata",      test_get_latest_metadata },
    { "write_metadata",           test_write_metadata },
    { "stream_metadata_changed",         test_metadata_changed },
    { "metadata_field_mask",      test_metadata_field_mask },
    /* Session caps */
    { "session_caps_narrow_only_the_served_view", test_session_caps_narrow_only_the_served_view },
    { "tx_wait_wakes_on_pause_target_or_failure", test_tx_wait_wakes_on_pause_target_or_failure },
    { "tx_format_drain_keeps_writes_open", test_tx_format_drain_keeps_writes_open },
#ifdef HAVE_SAMPLERATE
    /* TX conversion drain */
    { "tx_conv_drain_minimum_frame", test_tx_conv_drain_minimum_frame },
    { "tx_conv_drain_overlapping_calls", test_tx_conv_drain_overlapping_calls },
    { "tx_conv_drain_flushes_tail_and_resets", test_tx_conv_drain_flushes_tail_and_resets },
    { "tx_conv_drain_backpressure_preserves_unread", test_tx_conv_drain_backpressure_preserves_unread },
    { "tx_conv_drain_full_ring_no_overwrite", test_tx_conv_drain_full_ring_no_overwrite },
    { "tx_conv_drain_backend_timeout_retry", test_tx_conv_drain_backend_timeout_retry },
    { "tx_conv_drain_close_and_failed", test_tx_conv_drain_close_and_failed },
    { "resampled_tx_eob_waits_for_filter_tail", test_resampled_tx_eob_waits_for_filter_tail },
    { "tx_conv_muted_write_keeps_pacing", test_tx_conv_muted_write_keeps_pacing },
    { "passive_drain_does_not_block_resampled_eob", test_passive_drain_does_not_block_resampled_eob },
#endif
    { "tx_write_prepare_hook",    test_tx_write_prepare_hook },
    { NULL, NULL }
};
