/*
 *  Hamlib Icom network backend stream tests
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

/* Tests for the Hamlib-facing layer of the Icom network backend
 * (rigs/icom/icom_network.c), driven through the public rig_ API against the
 * in-process mock radio.
 *
 * This layer had no coverage at all while holding the stream_open error paths
 * where two buffer leaks lived, so the failure paths matter here as much as
 * the happy one. Run under -fsanitize=address to make the leak checks bite. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "acutest.h"
#include "icom_network_mock.h"

#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "hamlib/rig.h"
#include "hamlib/riglist.h"
#include "rig_internal.h"
#include "stream.h"
#include "stream_convert.h"
#include "stream_tx_lead.h"
#include "network_proto.h"
#include "icom.h"
#include "icom_defs.h"
#include "icom_network.h"
#include "network_session.h"
#include "network_utils.h"

#ifdef __MINGW32__
#define TEST_HARD_SOCKET_ERROR WSAECONNRESET
#define TEST_WOULD_BLOCK WSAEWOULDBLOCK
#else
#define TEST_HARD_SOCKET_ERROR ECONNREFUSED
#define TEST_WOULD_BLOCK EAGAIN
#endif

/* Open the IC-7610 network model against the mock radio on loopback. Returns
 * NULL if the open failed, having cleaned up. */
static RIG *open_against_mock(struct mock_server *m, const char *extra_conf)
{
    char port[16];
    RIG *rig = rig_init(RIG_MODEL_IC7610NET);

    if (rig == NULL) { return NULL; }

    SNPRINTF(port, sizeof(port), "%u", (unsigned)m->ctrl_port);
    rig_set_conf(rig, TOK_NET_USERNAME, "user");
    rig_set_conf(rig, TOK_NET_PASSWORD, "pass");
    rig_set_conf(rig, TOK_NET_CONTROL_PORT, port);

    if (extra_conf != NULL)
    {
        char copy[128];
        char *tok, *saveptr = NULL;
        SNPRINTF(copy, sizeof(copy), "%s", extra_conf);

        for (tok = strtok_r(copy, ",", &saveptr); tok != NULL;
                tok = strtok_r(NULL, ",", &saveptr))
        {
            char *eq = strchr(tok, '=');

            if (eq)
            {
                *eq = '\0';
                rig_set_conf(rig, rig_token_lookup(rig, tok), eq + 1);
            }
        }
    }

    rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), "127.0.0.1");

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        return NULL;
    }

    return rig;
}

/* rig_stream_open takes a library-allocated config whose struct_size gates
 * compatibility, and the stream type travels inside it. */
static int stream_open_native(RIG *rig, rig_stream_type_t type,
                              rig_stream_format_t format, int rate,
                              int channels, uint32_t require_native,
                              rig_stream_t **stream)
{
    struct rig_stream_config *config = rig_stream_config_alloc();
    int ret;

    if (config == NULL) { return -RIG_ENOMEM; }

    config->type = type;
    config->format = format;
    config->sample_rate = rate;
    config->channels = channels;
    config->require_native = require_native;

    ret = rig_stream_open(rig, config, stream);
    rig_stream_config_free(config);   /* the stream keeps its own copy */

    return ret;
}

static int stream_open(RIG *rig, rig_stream_type_t type,
                       rig_stream_format_t format, int rate, int channels,
                       rig_stream_t **stream)
{
    return stream_open_native(rig, type, format, rate, channels,
                              RIG_STREAM_CONV_NONE, stream);
}

/* The whole point of the backend: open the rig over the network and get a
 * working CI-V path. */
void test_stream_rig_open_close(void)
{
    struct mock_server mock;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    TEST_CHECK(rig->caps->rig_model == RIG_MODEL_IC7610NET);
    TEST_CHECK(rig->caps->port_type == RIG_PORT_CUSTOM);

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* async=1 asks for the frontend's reader thread, which waits on the rig port.
 * A network rig's port has no descriptor: its CI-V comes through the session,
 * which routes transceive and scope frames itself. The rig must still open
 * and close. */
void test_stream_async_conf_is_harmless(void)
{
    struct mock_server mock;
    RIG *rig;
    char val[16] = "";

    mock_start(&mock);
    rig = open_against_mock(&mock, "async=1");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK_(STATE(rig)->async_data_handler_priv_data == NULL,
                "no async reader thread on the rig port");
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "async"), val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK_(strcmp(val, "1") == 0,
                "async reads back as %s after rig_open(), set to 1", val);

    /* Long enough for a reader thread to be waiting on the port. */
    usleep(200 * 1000);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A rig_open() that fails leaves the configuration as the application set it. */
void test_stream_async_conf_survives_failed_open(void)
{
    RIG *rig = rig_init(RIG_MODEL_IC7760NET);
    char address[300];
    char val[16] = "";

    TEST_ASSERT(rig != NULL);
    memset(address, 'a', sizeof(address) - 1);
    address[sizeof(address) - 1] = '\0';
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "async"), "1") == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"),
                            address) == RIG_OK);

    /* The address is longer than a radio's host name may be. */
    TEST_CHECK(rig_open(rig) == -RIG_EINVAL);

    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "async"), val,
                             sizeof(val)) == RIG_OK);
    TEST_CHECK_(strcmp(val, "1") == 0,
                "async reads back as %s after a failed rig_open(), set to 1",
                val);

    rig_cleanup(rig);
}

/* Open and close every advertised stream type. Exercises the buffer
 * allocation, codec setup and thread start/stop in stream_open/stream_close. */
void test_stream_open_close_each_type(void)
{
    static const rig_stream_type_t types[] =
    {
        RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX
    };
    struct mock_server mock;
    RIG *rig;
    size_t i;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    for (i = 0; i < sizeof(types) / sizeof(types[0]); i++)
    {
        rig_stream_t *stream = NULL;
        int ret = stream_open(rig, types[i], RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                              &stream);
        TEST_CHECK(ret == RIG_OK);
        TEST_MSG("stream type %d open: %s", (int)types[i], rigerror(ret));

        if (ret == RIG_OK)
        {
            TEST_CHECK(stream != NULL);
            TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        }
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

struct tx_frame_gate
{
    pthread_mutex_t release;
    HAMLIB_ATOMIC int reached;
};

static int gate_partial_frame(enum rig_debug_level_e level, rig_ptr_t arg,
                              const char *fmt, va_list args)
{
    struct tx_frame_gate *gate = arg;

    if (level == RIG_DEBUG_WARN && strstr(fmt, "TX underrun, padded"))
    {
        /* All source bytes are now in the worker, before its first send. */
        gate->reached = 1;
        pthread_mutex_lock(&gate->release);
        pthread_mutex_unlock(&gate->release);
    }

    return vfprintf(stderr, fmt, args);
}

static int wait_for_partial_frame(struct tx_frame_gate *gate)
{
    int tries;

    for (tries = 0; tries < 5000 && !gate->reached; tries++) { usleep(1000); }

    return TEST_CHECK(gate->reached);
}

static void wait_for_tx_frame(struct mock_server *mock)
{
    int tries;

    for (tries = 0; tries < 5000 && (!mock->tx_audio_length[0]
                                     || !mock->tx_audio_length[1]); tries++)
    {
        usleep(1000);
    }
}

static void check_drain_waits_for_partial_tx_frame(const void *samples,
        size_t bytes, int rate, rig_stream_format_t format,
        const uint8_t expected[1920])
{
    struct mock_server mock;
    struct tx_frame_gate gate = { PTHREAD_MUTEX_INITIALIZER, 0 };
    enum rig_debug_level_e saved_level;
    rig_stream_t *tx = NULL;
    RIG *rig;
    size_t written = 0;
    size_t first = sizeof(mock.tx_audio[0]);

    rig_get_debug(&saved_level);
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(gate_partial_frame, &gate);
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_CHECK(rig != NULL);

    if (!rig) { goto done; }

    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                           format, rate, 1, &tx) == RIG_OK);

    if (!tx) { goto done; }

    pthread_mutex_lock(&gate.release);
    TEST_CHECK(rig_stream_write(rig, tx, samples, bytes, &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == bytes);

    if (rate != 48000)
    {
        /* Finishing conversion supplies the short frame to the worker. */
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
    }

    if (wait_for_partial_frame(&gate))
    {
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_ETIMEOUT);
        TEST_CHECK(rig_stream_drain(rig, tx, 20) == -RIG_ETIMEOUT);
    }

    pthread_mutex_unlock(&gate.release);

    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    wait_for_tx_frame(&mock);

    TEST_CHECK(mock.tx_audio_length[0] == first);
    TEST_CHECK(mock.tx_audio_length[1] == 1920 - first);

    if (mock.tx_audio_length[0] == first
            && mock.tx_audio_length[1] == 1920 - first)
    {
        TEST_CHECK(memcmp(mock.tx_audio[0], expected, first) == 0);
        TEST_CHECK(memcmp(mock.tx_audio[1], expected + first,
                          1920 - first) == 0);
    }

done:

    if (rig)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
    rig_set_debug_callback(NULL, NULL);
    rig_set_debug(saved_level);
    pthread_mutex_destroy(&gate.release);
}

static void test_drain_waits_for_partial_tx_frame(void)
{
    int16_t samples[701] = { 0x5151 };
    uint8_t expected[1920] = { 0 };  /* one 20 ms native frame */

    samples[700] = 0x2727;  /* nonzero tail in the second datagram */
    memcpy(expected, samples, sizeof(samples));
    check_drain_waits_for_partial_tx_frame(samples, sizeof(samples), 48000,
                                           RIG_STREAM_FORMAT_PCM_S16, expected);
}

#ifdef HAVE_SAMPLERATE
static void test_drain_converted_tx_frame(void)
{
    float input[32], resampled[128];
    int16_t expected[960] = { 0 };
    size_t count = 128;

    for (size_t i = 0; i < 32; i++)
    {
        input[i] = i & 1 ? 0.125f : 0.375f;
    }

    TEST_ASSERT(rig_stream_resample(input, 12000, resampled, 48000, 32,
                                    &count, 1, RIG_RESAMPLE_MEDIUM) == 0);
    TEST_ASSERT(count == 128);
    TEST_ASSERT(rig_stream_convert(resampled, RIG_STREAM_FORMAT_PCM_F32, expected,
                                   RIG_STREAM_FORMAT_PCM_S16, count, 1) == 0);
    check_drain_waits_for_partial_tx_frame(input, sizeof(input), 12000,
                                           RIG_STREAM_FORMAT_PCM_F32,
                                           (const uint8_t *)expected);
}
#endif

static void assert_replay_answers_idle(struct mock_server *mock,
                                       uint16_t sequence);
static int wait_for_tx_packets_and_bytes(struct mock_server *mock,
        int want_packets, int want_bytes);

/* Fail the first fragment at the local send boundary, then allow later sends. Drain
 * still has to account for the frame the backend could not deliver. */
static void test_drain_remembers_failed_tx_frame(void)
{
    struct mock_server mock;
    struct icom_network_session *session;
    rig_stream_t *tx = NULL;
    uint8_t frame[1920] = { 0 };
    size_t partial = sizeof(frame) - 2;
    size_t written = 0;
    struct tx_frame_gate gate = { PTHREAD_MUTEX_INITIALIZER, 0 };
    enum rig_debug_level_e saved_level;
    RIG *rig;

    rig_get_debug(&saved_level);
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(gate_partial_frame, &gate);
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16,
                                48000, 1, &tx) == RIG_OK)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    icom_network_session_test_fail_next_audio_send(session);
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written, 0,
                                NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == -RIG_EIO);

    pthread_mutex_lock(&gate.release);
    frame[0] = 0x53;
    TEST_CHECK(rig_stream_write(rig, tx, frame, partial, &written, 0,
                                NULL) == RIG_OK);
    TEST_CHECK(written == partial);

    if (wait_for_partial_frame(&gate))
    {
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    }

    pthread_mutex_unlock(&gate.release);

    int expected = (int)(2 * sizeof(frame) - sizeof(mock.tx_audio[0]));

    if (TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 3, expected)))
    {
        /* The first arrival is the second fragment. */
        uint16_t failed = (uint16_t)(mock.audio_tx_sequences[0] - 1);
        assert_replay_answers_idle(&mock, failed);
    }

    TEST_CHECK(mock.tx_audio_length[0] == 0);
    TEST_CHECK(mock.tx_audio_length[1] == sizeof(frame) - sizeof(mock.tx_audio[0]));

    if (TEST_CHECK(mock.tx_audio_length[2] == sizeof(mock.tx_audio[0])))
    {
        TEST_CHECK(mock.tx_audio[2][0] == frame[0]);
    }

    TEST_CHECK(mock.tx_audio_length[3] == sizeof(frame) - sizeof(mock.tx_audio[0]));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

    tx = NULL;
    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX, RIG_STREAM_FORMAT_PCM_S16,
                           48000, 1, &tx) == RIG_OK);

    if (tx)
    {
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    }

done:

    if (rig)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
    rig_set_debug_callback(NULL, NULL);
    rig_set_debug(saved_level);
    pthread_mutex_destroy(&gate.release);
}

/* Opening the same stream twice, and closing twice, must not corrupt state or
 * leak the second allocation. */
void test_stream_reopen(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    RIG *rig;
    int cycle;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    for (cycle = 0; cycle < 3; cycle++)
    {
        TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                               RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                               &stream) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        stream = NULL;
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A configuration the backend cannot satisfy must be refused, and refusing it
 * must not leak the buffers allocated before the check. This is the path both
 * stream_open leaks lived on. */
void test_stream_open_rejects_bad_config(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* a rate the radio never advertised, with resampling unavailable for I/Q */
    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_IQ_RX,
                           RIG_STREAM_FORMAT_IQ_CS16, 96000, 1,
                           &stream) != RIG_OK);

    /* a channel count outside the advertised range */
    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                           RIG_STREAM_FORMAT_PCM_S16, 48000, 8,
                           &stream) != RIG_OK);

    /* the rig stays usable afterwards */
    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                           RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                           &stream) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* Closing the rig with a stream still open must tear the stream down rather
 * than leaving its thread running on freed state. */
void test_stream_left_open_at_rig_close(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                           RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                           &stream) == RIG_OK);

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* I/Q mode selects the stereo wire codec at connect; the resulting session
 * must still open an I/Q stream. */
void test_stream_iq_mode(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_iq_mode=1");
    TEST_ASSERT(rig != NULL);

    TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_IQ_RX,
                           RIG_STREAM_FORMAT_IQ_CS16, 48000, 1,
                           &stream) == RIG_OK);

    if (stream) { TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK); }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* stream_open allocates its buffers before bringing the audio flow up, so a
 * failure there must release all of them. Nothing else exercises this path, so
 * a leak on it is otherwise invisible. Meaningful under -fsanitize=address;
 * without it this still proves the failure is reported rather than swallowed. */
void test_stream_open_fails_after_alloc(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    RIG *rig;
    int i;

    mock_start(&mock);
    mock.no_audio_port = 1;      /* audio_start will refuse */

    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* repeat: a single leak is easy to miss, a repeated one is not */
    for (i = 0; i < 5; i++)
    {
        int ret = stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                              RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &stream);
        TEST_CHECK(ret != RIG_OK);
        TEST_MSG("attempt %d should have failed, got %s", i, rigerror(ret));
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* Find a backend's own declared entry, which is the native truth. This is not
 * rig_stream_caps_at(): that serves the wider effective set the frontend
 * derives, so it would report formats no Icom radio ever produces. */
/* The model declaration: what this radio can do across every configuration,
 * which is what dump_caps reports and what no session may ever rewrite. */
static const struct rig_stream_caps *native_entry(RIG *rig,
        rig_stream_type_t type)
{
    const struct rig_stream_caps *c = rig->caps->stream_caps;
    int i;

    for (i = 0; c != NULL && c[i].formats != 0; i++)
    {
        if (c[i].type == type)
        {
            return &c[i];
        }
    }

    return NULL;
}


/* The served view: what this session can actually open, which is where a
 * negotiated geometry shows up (in the native_* fields). */
static const struct rig_stream_caps *session_entry(RIG *rig,
        rig_stream_type_t type)
{
    int count = rig_stream_caps_count(rig);
    int i;

    for (i = 0; i < count; i++)
    {
        const struct rig_stream_caps *c = rig_stream_caps_at(rig, i);

        if (c != NULL && c->type == type)
        {
            return c;
        }
    }

    return NULL;
}


/* Every wire codec decodes to the same S16 pivot, and the I/Q payload is
 * already CS16, so those are the only formats this hardware has. Declaring
 * the float variants too would label a frontend conversion as native, and an
 * application asking for `require_native` with FORMAT (or ALL) would then be
 * handed converted samples as if they were the radio's own bytes. */
void test_caps_declare_native_only(void)
{
    struct mock_server mock;
    RIG *rig;
    const struct rig_stream_caps *audio, *iq;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* Exactly the two the hardware reaches without help: the pivot every codec
     * decodes to, and the unsigned bytes the 8-bit LPCM codecs put on the wire
     * as they are. Nothing that would only be reachable through a frontend
     * conversion stage belongs here -- F32 above all. */
    audio = native_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->formats == (RIG_STREAM_FORMAT_PCM_S16
                                  | RIG_STREAM_FORMAT_PCM_U8));
    TEST_MSG("audio RX native formats = 0x%x", (unsigned)audio->formats);

    iq = native_entry(rig, RIG_STREAM_TYPE_IQ_RX);

    if (iq != NULL)
    {
        TEST_CHECK(iq->formats == RIG_STREAM_FORMAT_IQ_CS16);
        TEST_MSG("I/Q native formats = 0x%x", (unsigned)iq->formats);
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* The mask lets an application demand exactly the stages that matter to it.
 * For an Icom session that is the sample rate: the radio serves one rate per
 * connection, so resampling means the stream is not what the radio sends,
 * while a format change is just arithmetic on the same samples. */
void test_require_native_rate_allows_format_conversion(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    int ret, conv;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* float at the negotiated rate: FORMAT converts, nothing resamples */
    ret = stream_open_native(rig, RIG_STREAM_TYPE_AUDIO_RX,
                             RIG_STREAM_FORMAT_PCM_F32, 48000, 1,
                             RIG_STREAM_CONV_RATE, &stream);
    TEST_CHECK_(ret == RIG_OK, "open with require_native=RATE: %s",
                rigerror2(ret));

    if (ret == RIG_OK)
    {
        conv = rig_stream_get_conversions(stream);
        TEST_CHECK_((conv & RIG_STREAM_CONV_FORMAT) != 0,
                    "conversions=0x%x, expected a format stage", (unsigned)conv);
        TEST_CHECK_((conv & RIG_STREAM_CONV_RATE) == 0,
                    "conversions=0x%x, expected no rate stage", (unsigned)conv);
        rig_stream_close(rig, stream);
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* The same demand at a rate this session did not negotiate has to be refused:
 * serving it would mean resampling, which is the one stage that was ruled out. */
void test_require_native_rate_refuses_resampling(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    int ret, resampling;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* The same request without the demand: served by resampling, which is what
     * makes the refusal below the demand's doing and not a missing rate. Built
     * without libsamplerate the frontend cannot resample at all, and the open
     * fails before require_native is ever consulted -- then all this can say is
     * that the demanded open fails too. */
    ret = stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                      RIG_STREAM_FORMAT_PCM_S16, 24000, 1, &stream);
    resampling = (ret == RIG_OK);

    if (resampling)
    {
        int conv = rig_stream_get_conversions(stream);
        TEST_CHECK_((conv & RIG_STREAM_CONV_RATE) != 0,
                    "conversions=0x%x, expected a rate stage", (unsigned)conv);
        rig_stream_close(rig, stream);
    }
    else
    {
        TEST_MSG("no resampling in this build: a foreign rate returns %s",
                 rigerror2(ret));
    }

    stream = NULL;
    ret = stream_open_native(rig, RIG_STREAM_TYPE_AUDIO_RX,
                             RIG_STREAM_FORMAT_PCM_S16, 24000, 1,
                             RIG_STREAM_CONV_RATE, &stream);

    if (resampling)
    {
        TEST_CHECK_(ret == -RIG_ENAVAIL, "got %s, expected -RIG_ENAVAIL",
                    rigerror2(ret));
    }
    else
    {
        TEST_CHECK_(ret != RIG_OK, "opened at a rate this build cannot serve");
    }

    if (ret == RIG_OK) { rig_stream_close(rig, stream); }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* The same demand on the channel count, which needs no resampling support and
 * so tests the mask's refusal everywhere: this session's codec carries one
 * channel, and stereo can only be had by mapping it. */
void test_require_native_channels_refuses_mapping(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    int ret, conv;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* without the demand: served, with a channel stage */
    ret = stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                      RIG_STREAM_FORMAT_PCM_S16, 48000, 2, &stream);
    TEST_CHECK_(ret == RIG_OK, "stereo from a mono session: %s", rigerror2(ret));

    if (ret == RIG_OK)
    {
        conv = rig_stream_get_conversions(stream);
        TEST_CHECK_((conv & RIG_STREAM_CONV_CHANNELS) != 0,
                    "conversions=0x%x, expected a channel stage", (unsigned)conv);
        rig_stream_close(rig, stream);
    }

    /* with it: refused, and the format is left free */
    stream = NULL;
    ret = stream_open_native(rig, RIG_STREAM_TYPE_AUDIO_RX,
                             RIG_STREAM_FORMAT_PCM_S16, 48000, 2,
                             RIG_STREAM_CONV_CHANNELS, &stream);
    TEST_CHECK_(ret == -RIG_ENAVAIL, "got %s, expected -RIG_ENAVAIL",
                rigerror2(ret));

    if (ret == RIG_OK) { rig_stream_close(rig, stream); }

    /* and the demand does not stand in the way of a format change at the
     * session's own channel count */
    stream = NULL;
    ret = stream_open_native(rig, RIG_STREAM_TYPE_AUDIO_RX,
                             RIG_STREAM_FORMAT_PCM_F32, 48000, 1,
                             RIG_STREAM_CONV_CHANNELS, &stream);
    TEST_CHECK_(ret == RIG_OK, "mono float with require_native=CHANNELS: %s",
                rigerror2(ret));

    if (ret == RIG_OK) { rig_stream_close(rig, stream); }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* Demanding every stage is the strict case: the wire pivot at the negotiated
 * rate and the codec's own channel count is served with nothing in between. */
void test_require_native_all_opens_untouched(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    int ret, conv;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    ret = stream_open_native(rig, RIG_STREAM_TYPE_AUDIO_RX,
                             RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                             RIG_STREAM_CONV_ALL, &stream);
    TEST_CHECK_(ret == RIG_OK, "open with require_native=ALL: %s",
                rigerror2(ret));

    if (ret == RIG_OK)
    {
        conv = rig_stream_get_conversions(stream);
        TEST_CHECK_(conv == RIG_STREAM_CONV_NONE,
                    "conversions=0x%x, expected a native stream", (unsigned)conv);
        rig_stream_close(rig, stream);
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* A session fixes one audio rate at connect and changing it means
 * reconnecting, so once open that is the only rate the backend can serve.
 * Leaving the whole hardware list advertised would let the frontend resolve
 * to a native rate no stream could be opened at. */
void test_audio_rate_pinned_to_session(void)
{
    struct mock_server mock;
    RIG *rig;
    const struct rig_stream_caps *audio;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_sample_rate=2");
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);

    TEST_CHECK(audio->native_sample_rates[0] > 0);
    TEST_CHECK(audio->native_sample_rates[1] == 0);
    TEST_MSG("expected one pinned rate, got %d then %d",
             audio->native_sample_rates[0], audio->native_sample_rates[1]);

    /* The model declaration keeps every rate the radio can be configured
     * for: it is shared by every rig of this model and describes the
     * hardware, not this connection. */
    audio = native_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->sample_rates[1] != 0);
    TEST_MSG("the model declaration was narrowed to a single rate");

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* The negotiated codec fixes the channel count as firmly as it fixes the
 * rate, and getting this wrong is silent: handing stereo to a mono codec is
 * refused nowhere, the wire bytes are just read as twice as many mono
 * samples and the radio transmits at double speed. */
void test_audio_channels_pinned_to_codec(void)
{
    struct mock_server mock;
    RIG *rig;
    const struct rig_stream_caps *audio;

    /* No token: the radio defaults to mono LPCM16. */
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->native_channels[0] == 1 && audio->native_channels[1] == 0);
    TEST_MSG("mono codec, got %d then %d", audio->native_channels[0],
             audio->native_channels[1]);

    /* I/Q rides the two slots of a stereo codec as one complex channel, so a
     * mono session cannot carry it. Advertising it anyway would let an
     * application open a stream that hands it mono audio to read as I/Q. */
    TEST_CHECK(session_entry(rig, RIG_STREAM_TYPE_IQ_RX) == NULL);
    TEST_MSG("a mono session must not offer I/Q");

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);

    /* net_rx_codec=3 is the stereo LPCM16, which really does make 2 native. */
    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=3");
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->native_channels[0] == 2 && audio->native_channels[1] == 0);
    TEST_MSG("stereo codec, got %d then %d", audio->native_channels[0],
             audio->native_channels[1]);

    /* Now the two slots exist, so I/Q is carryable -- as a single complex
     * channel, never as two. */
    audio = session_entry(rig, RIG_STREAM_TYPE_IQ_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->native_channels[0] == 1 && audio->native_channels[1] == 0);
    TEST_MSG("I/Q is one complex channel, got %d then %d",
             audio->native_channels[0], audio->native_channels[1]);

    /* Receive and transmit negotiate separate codecs, so the transmit entry
     * follows its own: every transmit codec the protocol offers is mono, and
     * transmit is the direction where a stereo stream reaching a mono codec
     * puts the radio on the air at double speed. */
    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_TX);

    if (audio != NULL)
    {
        TEST_CHECK(audio->native_channels[0] == 1
                   && audio->native_channels[1] == 0);
        TEST_MSG("transmit codec is mono, got %d then %d",
                 audio->native_channels[0], audio->native_channels[1]);
    }

    /* Through all of that the model declaration still offers both counts. */
    audio = native_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->channels[0] == 1 && audio->channels[1] == 2);
    TEST_MSG("the model declaration was narrowed to the session's channels");

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* The backend serves only its native configuration, so a request outside it
 * has to be met by the frontend: it must still open, and say which stages are
 * carrying it. */
void test_non_native_request_is_converted(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    int rate;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    /* The session's rate, not the model's first: opening at a rate this
     * connection did not negotiate needs a resampler that is not in every
     * build. */
    rate = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX)->native_sample_rates[0];

    if (stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                    RIG_STREAM_FORMAT_PCM_F32, rate, 1, &stream) == RIG_OK)
    {
        TEST_CHECK((rig_stream_get_conversions(stream)
                    & RIG_STREAM_CONV_FORMAT) != 0);
        TEST_MSG("F32 is not native here, so a format stage must be active");
        rig_stream_close(rig, stream);
    }
    else
    {
        TEST_CHECK(0);
        TEST_MSG("a convertible request must still open");
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* The 8-bit LPCM codecs carry UNSIGNED samples, unlike the signed 16-bit ones,
 * so they are the wire's PCM_U8. An application that asks for S16 over one of
 * them still gets S16 -- the frontend widens it -- and the byte count is the
 * tell that the widening happened at all: one 8-bit wire sample must arrive as
 * two. Reading the wire as S16 instead would be silent, the bytes accepted and
 * the counters clean, and what came out would be noise at half the rate. */
void test_linear8_is_widened_to_the_pivot(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    size_t got = 0;
    int rate;
    int tries;

    /* net_rx_codec=1 is LPCM 1ch 8-bit. */
    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=1");
    TEST_ASSERT(rig != NULL);

    rate = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX)->native_sample_rates[0];

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, rate, 1,
                            &stream) == RIG_OK);

    /* The mock emits one audio packet of mock_audio when the stream goes
     * live; give the receive thread a moment to decode it. */
    for (tries = 0; tries < 50 && got == 0; tries++)
    {
        rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100, NULL);
    }

    TEST_CHECK(got == sizeof(mock_audio) * 2);
    TEST_MSG("expected %zu pivot bytes from %zu 8-bit wire bytes, got %zu",
             sizeof(mock_audio) * 2, sizeof(mock_audio), got);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* Choosing an 8-bit codec halves the network traffic, and its wire samples are
 * unsigned bytes -- PCM_U8 exactly. So a session that negotiated one can serve
 * a U8 stream with no conversion anywhere: the bytes an application reads are
 * the bytes that crossed the network. Widening them to the pivot only for the
 * frontend to narrow them back is lossless but pure waste, and it would also
 * misreport the stream as converted. */
void test_linear8_serves_u8_natively(void)
{
    struct mock_server mock;
    RIG *rig;
    rig_stream_t *stream = NULL;
    const struct rig_stream_caps *audio;
    uint8_t buf[256];
    size_t got = 0;
    int rate;
    int tries;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=1");   /* LPCM 1ch 8bit */
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK(audio->native_formats == RIG_STREAM_FORMAT_PCM_U8);
    TEST_MSG("an 8-bit LPCM session serves U8 and nothing else natively, "
             "native=0x%x", (unsigned)audio->native_formats);
    /* S16 stays openable -- the frontend widens the pivot for anyone who wants
     * it -- but the session must not claim to serve it for free. */
    TEST_CHECK((audio->formats & RIG_STREAM_FORMAT_PCM_S16) != 0);
    TEST_MSG("S16 must still be reachable through conversion");

    rate = audio->native_sample_rates[0];

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_U8, rate, 1,
                            &stream) == RIG_OK);

    TEST_CHECK(rig_stream_get_conversions(stream) == RIG_STREAM_CONV_NONE);
    TEST_MSG("U8 over an 8-bit codec must need no conversion stage, got 0x%x",
             rig_stream_get_conversions(stream));

    for (tries = 0; tries < 50 && got == 0; tries++)
    {
        rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100, NULL);
    }

    /* One wire byte per sample, handed over as it arrived -- half of what the
     * same payload becomes once widened to the pivot. */
    TEST_CHECK(got == sizeof(mock_audio));
    TEST_MSG("expected the %zu wire bytes verbatim, got %zu",
             sizeof(mock_audio), got);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* uLaw is one byte on the wire too, and worth choosing for the same reason,
 * but it is companded rather than linear and Hamlib has no uLaw sample format.
 * It therefore has to reach the application through the pivot, and a session
 * that negotiated it must not claim otherwise. */
void test_mulaw_is_served_through_the_pivot(void)
{
    struct mock_server mock;
    RIG *rig;
    const struct rig_stream_caps *audio;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=2");   /* uLaw 1ch 8bit */
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK((audio->native_formats & RIG_STREAM_FORMAT_PCM_S16) != 0);
    TEST_MSG("uLaw still reaches the application, through the pivot");
    TEST_CHECK((audio->native_formats & RIG_STREAM_FORMAT_PCM_U8) == 0);
    TEST_MSG("uLaw bytes are companded, so they are not natively PCM_U8");

    /* It stays openable as U8 -- the frontend can convert the pivot to it.
     * What must not happen is the session claiming that costs nothing. */
    TEST_CHECK((audio->formats & RIG_STREAM_FORMAT_PCM_U8) != 0);
    TEST_MSG("U8 is still reachable through conversion");

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);

    /* A 16-bit codec is not U8 either, for the plainer reason. */
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);               /* LPCM 1ch 16bit */
    TEST_ASSERT(rig != NULL);

    audio = session_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK((audio->native_formats & RIG_STREAM_FORMAT_PCM_U8) == 0);
    TEST_MSG("a 16-bit codec has no 8-bit samples to hand over");

    /* The model declaration keeps both, because the model reaches both --
     * which one this connection serves is what the session view narrows. */
    audio = native_entry(rig, RIG_STREAM_TYPE_AUDIO_RX);
    TEST_ASSERT(audio != NULL);
    TEST_CHECK((audio->formats & RIG_STREAM_FORMAT_PCM_U8) != 0
               && (audio->formats & RIG_STREAM_FORMAT_PCM_S16) != 0);
    TEST_MSG("the model declaration was narrowed to the session's formats");

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* I/Q is IQ_CS16: {I,Q} pairs of signed 16-bit samples. Three codecs carry two
 * wire slots, but only LPCM16S carries them as signed 16-bit -- uLaw-stereo is
 * companded and LPCM8S is unsigned bytes. Offering I/Q over either of those
 * would hand an application bytes it reads as complex samples and hears as
 * noise, with every counter clean, so a session must not advertise it. */
void test_iq_needs_the_16bit_stereo_codec(void)
{
    struct mock_server mock;
    RIG *rig;

    /* net_rx_codec=3 is LPCM 2ch 16bit -- the one that really carries I/Q. */
    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=3");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(session_entry(rig, RIG_STREAM_TYPE_IQ_RX) != NULL);
    TEST_MSG("the 16-bit stereo codec must offer I/Q");
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);

    /* net_rx_codec=4 is uLaw 2ch: two slots, but companded bytes. */
    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=4");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(session_entry(rig, RIG_STREAM_TYPE_IQ_RX) == NULL);
    TEST_MSG("uLaw is companded, so its two slots are not {I,Q} samples");
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);

    /* net_rx_codec=5 is LPCM 2ch 8bit: two slots, but unsigned bytes. */
    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_codec=5");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(session_entry(rig, RIG_STREAM_TYPE_IQ_RX) == NULL);
    TEST_MSG("8-bit samples are not IQ_CS16");
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* ---- loss accounting and failure, end to end ---- */

static void script_audio(struct mock_server *mock, const uint16_t *seqs,
                         int count)
{
    int i;

    for (i = 0; i < count; i++)
    {
        mock->audio_script[i] = seqs[i];
        mock->audio_script_bytes[i] = 16;
    }

    mock->audio_script_count = count;
    mock->audio_script_go = 1;
}

/* Read until want bytes arrived or 20 idle reads passed, OR-ing drop flags and
 * summing index holes. */
static size_t read_all(RIG *rig, rig_stream_t *stream, uint8_t *buf,
                       size_t want, uint8_t *flags, uint32_t *dropped)
{
    size_t total = 0;
    int idle = 0;

    *flags = 0;
    *dropped = 0;

    while (total < want && idle < 20)
    {
        struct rig_stream_read_info info;
        size_t got = 0;

        if (rig_stream_read(rig, stream, buf + total, want - total, &got, 100,
                            &info) == RIG_OK && got > 0)
        {
            total += got;
            *flags |= info.drop_flags;
            *dropped += info.dropped_samples;
            idle = 0;
        }
        else
        {
            idle++;
        }
    }

    return total;
}

/* A lost audio packet is concealed with silence where it belongs: the stream
 * keeps its timeline, the read reports GAP|CONCEALED, and the loss reaches the
 * stream statistics instead of vanishing. No retransmit is asked for at the
 * default window of 0. */
void test_rx_audio_gap_concealed(void)
{
    static const uint16_t script[] = { 1, 2, 4 };
    struct mock_server mock;
    struct rig_stream_stats st;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    uint8_t flags;
    uint32_t dropped;
    size_t got;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &stream) == RIG_OK);

    /* The stream-open packet (8 samples) first, then the script. */
    got = read_all(rig, stream, buf, sizeof(mock_audio), &flags, &dropped);
    TEST_ASSERT(got == sizeof(mock_audio));

    script_audio(&mock, script, 3);
    got = read_all(rig, stream, buf, 4 * 16, &flags, &dropped);

    TEST_CHECK_(got == 4 * 16, "got %zu bytes: 1, 2, a 16-byte fill, 4", got);

    if (got == 4 * 16)
    {
        int16_t v[4];
        int i;

        for (i = 0; i < 4; i++)
        {
            v[i] = (int16_t)(buf[i * 16] | (buf[i * 16 + 1] << 8));
        }

        TEST_CHECK_(v[0] == 1 && v[1] == 2 && v[2] == 0 && v[3] == 4,
                    "sample runs %d %d %d %d, expected 1 2 0(fill) 4",
                    v[0], v[1], v[2], v[3]);
    }

    TEST_CHECK_(flags == (RIG_STREAM_DROP_GAP | RIG_STREAM_DROP_CONCEALED),
                "drop_flags=0x%x", flags);
    TEST_CHECK(dropped == 0);

    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.gaps == 1, "gaps=%u", st.gaps);
    TEST_CHECK_(st.concealed_samples_gap == 8, "concealed=%llu",
                (unsigned long long)st.concealed_samples_gap);
    TEST_CHECK(st.dropped_samples_gap == 0);
    TEST_CHECK(st.fail_reason == RIG_COMM_REASON_NONE);
    TEST_CHECK_(mock.audio_retransmit_requests == 0,
                "window 0 must not request retransmits, saw %d",
                mock.audio_retransmit_requests);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A lost I/Q packet is a hole in the sample index, never invented samples. */
void test_rx_iq_gap_marked(void)
{
    static const uint16_t script[] = { 1, 2, 4 };
    struct mock_server mock;
    struct rig_stream_stats st;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    uint8_t flags;
    uint32_t dropped;
    size_t got;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_iq_mode=1");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_IQ_RX,
                            RIG_STREAM_FORMAT_IQ_CS16, 48000, 1,
                            &stream) == RIG_OK);

    got = read_all(rig, stream, buf, sizeof(mock_audio), &flags, &dropped);
    TEST_ASSERT(got == sizeof(mock_audio));

    script_audio(&mock, script, 3);
    got = read_all(rig, stream, buf, 3 * 16, &flags, &dropped);

    TEST_CHECK_(got == 3 * 16, "got %zu bytes: no fill for I/Q", got);
    TEST_CHECK_(flags & RIG_STREAM_DROP_GAP, "drop_flags=0x%x", flags);
    TEST_CHECK(!(flags & RIG_STREAM_DROP_CONCEALED));
    TEST_CHECK_(dropped == 4, "dropped_samples=%u (16 bytes / 4)", dropped);

    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK(st.gaps == 1);
    TEST_CHECK_(st.dropped_samples_gap == 4, "dropped_samples_gap=%llu",
                (unsigned long long)st.dropped_samples_gap);
    TEST_CHECK(st.concealed_samples_gap == 0);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* With a reorder window, a packet the radio resends in answer to the backend's
 * request fills its place: the stream sees no loss at all. */
void test_rx_audio_window_recovers_retransmit(void)
{
    static const uint16_t script[] = { 1, 2, 4 };
    struct mock_server mock;
    struct rig_stream_stats st;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    uint8_t flags;
    uint32_t dropped;
    size_t got;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_rx_latency=300");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &stream) == RIG_OK);

    got = read_all(rig, stream, buf, sizeof(mock_audio), &flags, &dropped);
    TEST_ASSERT(got == sizeof(mock_audio));

    mock.audio_withheld = 3;
    mock.audio_withheld_bytes = 16;
    script_audio(&mock, script, 3);
    got = read_all(rig, stream, buf, 4 * 16, &flags, &dropped);

    TEST_CHECK_(got == 4 * 16, "got %zu bytes", got);

    if (got == 4 * 16)
    {
        TEST_CHECK(buf[32] == 3 && buf[48] == 4);
    }

    TEST_CHECK_(flags == 0, "drop_flags=0x%x", flags);
    TEST_CHECK(mock.audio_retransmit_requests >= 1);
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK(st.gaps == 0);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A jump too long to be a loss (a restart of the radio's counter) is reported
 * as an unsized gap: nothing is invented, and the event is still counted. */
void test_rx_audio_restart_unsized(void)
{
    static const uint16_t script[] = { 1, 2, 900 };
    struct mock_server mock;
    struct rig_stream_stats st;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    uint8_t flags;
    uint32_t dropped;
    size_t got;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &stream) == RIG_OK);

    got = read_all(rig, stream, buf, sizeof(mock_audio), &flags, &dropped);
    TEST_ASSERT(got == sizeof(mock_audio));

    script_audio(&mock, script, 3);
    got = read_all(rig, stream, buf, 3 * 16, &flags, &dropped);

    TEST_CHECK_(got == 3 * 16, "got %zu bytes: no fill for an unsized gap", got);
    TEST_CHECK_(flags & RIG_STREAM_DROP_UNSIZED, "drop_flags=0x%x", flags);
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.gaps_unknown == 1, "gaps_unknown=%u", st.gaps_unknown);
    TEST_CHECK(st.concealed_samples_gap == 0);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* Time anchors carry the backend's own sample position, so under RX rate
 * conversion the frontend's rescale is applied once. The mock's stream-open
 * packet is 8 samples at 48 kHz, i.e. 4 samples in a 24 kHz stream. */
void test_rx_anchor_index_under_rate_conversion(void)
{
    struct mock_server mock;
    struct rig_stream_time_anchor anchor;
    rig_stream_t *stream = NULL;
    uint8_t buf[256];
    size_t got = 0;
    int tries;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    if (stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_FORMAT_PCM_S16,
                    24000, 1, &stream) != RIG_OK)
    {
        /* No rate conversion in this build: nothing to check. */
        rig_close(rig);
        rig_cleanup(rig);
        mock_stop(&mock);
        return;
    }

    TEST_CHECK(rig_stream_get_conversions(stream) & RIG_STREAM_CONV_RATE);

    for (tries = 0; tries < 10; tries++)
    {
        rig_stream_read(rig, stream, buf, sizeof(buf), &got, 100, NULL);
    }

    /* The RX thread anchors once a second; let it push one after the packet. */
    usleep(1300 * 1000);

    TEST_CHECK(rig_stream_get_time_anchor(stream, &anchor) == RIG_OK);
    TEST_CHECK_(anchor.sample_index == 4,
                "anchor index %llu, expected 4 (8 native samples at half rate)",
                (unsigned long long)anchor.sample_index);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A radio that goes silent ends its streams with -RIG_EIO, both ways, and says
 * why: a reader is not left seeing an idle stream forever. */
void test_session_loss_fails_streams(void)
{
    struct mock_server mock;
    struct rig_stream_stats st;
    rig_stream_t *rx = NULL, *tx = NULL;
    uint8_t buf[256];
    size_t got = 0, written = 0;
    int ret = RIG_OK, tries;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_liveness_timeout=1000");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &rx) == RIG_OK);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);

    mock.go_silent = 1;

    /* Buffered data first, then the failure; timeouts until liveness trips. */
    for (tries = 0; tries < 100; tries++)
    {
        ret = rig_stream_read(rig, rx, buf, sizeof(buf), &got, 100, NULL);

        if (ret != RIG_OK && ret != -RIG_ETIMEOUT) { break; }
    }

    TEST_CHECK_(ret == -RIG_EIO, "read ended with %d, expected -RIG_EIO", ret);
    TEST_CHECK(rig_stream_get_stats(rig, rx, &st) == RIG_OK);
    TEST_CHECK_(st.fail_reason == RIG_COMM_REASON_LINK_TIMEOUT,
                "fail_reason=%u", st.fail_reason);

    memset(buf, 0, sizeof(buf));

    for (tries = 0; tries < 50; tries++)
    {
        ret = rig_stream_write(rig, tx, buf, sizeof(buf), &written, 100, NULL);

        if (ret != RIG_OK) { break; }

        usleep(20 * 1000);
    }

    TEST_CHECK_(ret == -RIG_EIO, "write ended with %d, expected -RIG_EIO", ret);

    rig_stream_close(rig, tx);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}


/* ---- the session's audio flow and its users ---- */

/* Script `count` 16-byte packets numbered from `first`, wait until the mock
 * has sent them, then give the session time to take them in. More than the
 * session's 64-payload queue holds, so anything left queued overflows. */
static void script_and_settle(struct mock_server *mock, uint16_t first,
                              int count)
{
    uint16_t seqs[256];
    int i, waited;

    for (i = 0; i < count; i++) { seqs[i] = (uint16_t)(first + i); }

    script_audio(mock, seqs, count);

    for (waited = 0; waited < 100 && mock->audio_script_go; waited++)
    {
        usleep(10 * 1000);
    }

    usleep(200 * 1000);
}

/* Read one payload's worth from a fresh RX stream and check that it is the
 * expected audio, arriving clean: no stale payloads, no overrun or loss booked
 * for audio that queued up before the stream existed. */
static void check_fresh_read(RIG *rig, rig_stream_t *stream,
                             const uint8_t *expect)
{
    struct rig_stream_stats st;
    uint8_t buf[64];
    uint8_t flags;
    uint32_t dropped;
    size_t got;

    got = read_all(rig, stream, buf, 16, &flags, &dropped);
    TEST_CHECK_(got == 16, "read %zu bytes, expected 16", got);

    if (got == 16)
    {
        TEST_CHECK_(memcmp(buf, expect, 16) == 0,
                    "first read was not the fresh payload (first sample %d)",
                    (int16_t)(buf[0] | (buf[1] << 8)));
    }

    TEST_CHECK_(flags == 0, "drop_flags=0x%x", flags);
    TEST_CHECK(rig_stream_get_stats(rig, stream, &st) == RIG_OK);
    TEST_CHECK_(st.overruns == 0, "overruns=%u", st.overruns);
    TEST_CHECK_(st.concealed_samples_overrun == 0, "concealed overrun=%llu",
                (unsigned long long)st.concealed_samples_overrun);
    TEST_CHECK_(st.gaps == 0, "gaps=%u", st.gaps);
}

/* Closing the last stream stops the audio flow, so an RX stream opened later
 * starts from the radio's fresh flow: nothing that arrived while no stream was
 * open is played, and the overflow it would have caused is not booked. */
void test_rx_reopen_reads_no_stale_audio(void)
{
    struct mock_server mock;
    rig_stream_t *stream = NULL;
    uint8_t buf[64];
    uint8_t flags;
    uint32_t dropped;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &stream) == RIG_OK);
    TEST_ASSERT(read_all(rig, stream, buf, sizeof(mock_audio), &flags,
                         &dropped) == sizeof(mock_audio));
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* Audio the radio sends while no stream is open. */
    script_and_settle(&mock, 1000, 100);

    /* The reopened flow starts with the radio's opening payload. */
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &stream) == RIG_OK);
    check_fresh_read(rig, stream, mock_audio);

    rig_stream_close(rig, stream);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A transmit stream keeps the flow running, and the received half of it queues
 * with nobody reading. An RX stream that joins later starts from the audio
 * arriving after it opened, not from that backlog. */
void test_rx_joining_tx_reads_no_stale_audio(void)
{
    static const uint16_t next[] = { 1100 };
    struct mock_server mock;
    rig_stream_t *tx = NULL, *rx = NULL;
    uint8_t expect[16];
    RIG *rig;
    int i;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);
    script_and_settle(&mock, 1000, 100);

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);

    /* The packet following the backlog in sequence: no gap before it. */
    script_audio(&mock, next, 1);

    for (i = 0; i < 8; i++)
    {
        expect[2 * i] = (uint8_t)(next[0] & 0xff);
        expect[2 * i + 1] = (uint8_t)(next[0] >> 8);
    }

    check_fresh_read(rig, rx, expect);

    rig_stream_close(rig, rx);
    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* AUDIO_RX and IQ_RX are two views of the one flow the radio sends, read from
 * one queue. Two readers would split the payloads between them, each booking
 * the other's share as lost, so the second RX stream of either kind is refused
 * -- and a handoff, closing one before opening the other, still works. */
void test_second_rx_stream_refused(void)
{
    struct mock_server mock;
    rig_stream_t *audio = NULL, *iq = NULL;
    int ret;
    RIG *rig;

    mock_start(&mock);
    rig = open_against_mock(&mock, "net_iq_mode=1");
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 2,
                            &audio) == RIG_OK);
    ret = stream_open(rig, RIG_STREAM_TYPE_IQ_RX, RIG_STREAM_FORMAT_IQ_CS16,
                      48000, 1, &iq);
    TEST_CHECK_(ret == -RIG_EINVAL, "I/Q open beside audio returned %d", ret);

    TEST_CHECK(rig_stream_close(rig, audio) == RIG_OK);
    audio = NULL;

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_IQ_RX,
                            RIG_STREAM_FORMAT_IQ_CS16, 48000, 1,
                            &iq) == RIG_OK);
    ret = stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_FORMAT_PCM_S16,
                      48000, 2, &audio);
    TEST_CHECK_(ret == -RIG_EINVAL, "audio open beside I/Q returned %d", ret);

    TEST_CHECK(rig_stream_close(rig, iq) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void wait_for_tx_packets(struct mock_server *mock, int want_packets)
{
    for (int i = 0; i < 500 && mock->audio_tx_packets < want_packets; i++)
    {
        usleep(1000);
    }
}

static void assert_replay_replays_audio(struct mock_server *mock,
                                        uint16_t sequence, int expected_bytes)
{
    int bytes_before = mock->audio_tx_bytes;
    int target = bytes_before + expected_bytes;

    mock_request_audio_replay(mock, sequence);

    for (int i = 0; i < 500 && mock->audio_tx_bytes < target; i++)
    {
        usleep(1000);
    }

    TEST_CHECK(mock->audio_tx_bytes == target);
}

static void assert_replay_answers_idle(struct mock_server *mock,
                                       uint16_t sequence)
{
    int bytes_before = mock->audio_tx_bytes;
    int idles_before = mock->audio_idle_count;

    mock_request_audio_replay(mock, sequence);

    for (int i = 0; i < 500 && mock->audio_idle_count == idles_before; i++)
    {
        usleep(1000);
    }

    TEST_CHECK(mock->audio_idle_count > idles_before);
    TEST_CHECK(mock->audio_idle_sequence == sequence);
    TEST_CHECK(mock->audio_tx_bytes == bytes_before);
}

static int wait_for_ring_empty(struct rig_stream *stream)
{
    for (int i = 0; i < 500; i++)
    {
        if (stream_ringbuf_available(&stream->ringbuf) == 0)
        {
            return 1;
        }

        usleep(1000);
    }

    return 0;
}

static void test_tx_close_discards_replay_history(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *rx = NULL;
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);

    int16_t frame[960];

    for (size_t i = 0; i < 960; i++)
    {
        frame[i] = 1000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                20, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));

    /* One 1920-byte LPCM16 frame travels as 1364 + 556 byte fragments. */
    wait_for_tx_packets(&mock, 2);
    TEST_ASSERT(mock.audio_tx_packets == 2);
    TEST_ASSERT(mock.audio_tx_bytes == (int)sizeof(frame));

    uint16_t seq0 = (uint16_t)mock.audio_tx_sequences[0];
    uint16_t seq1 = (uint16_t)mock.audio_tx_sequences[1];

    /* Both fragments replay while the TX stream is open. */
    assert_replay_replays_audio(&mock, seq0, ICOM_NETWORK_AUDIO_MAX_PAYLOAD);
    assert_replay_replays_audio(&mock, seq1,
                                (int)sizeof(frame) - ICOM_NETWORK_AUDIO_MAX_PAYLOAD);

    /* Closing TX while RX keeps the audio socket alive clears replay history:
     * retransmit requests for both prior sequences get IDLE replies instead of
     * replaying canceled TX audio. */
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    tx = NULL;

    assert_replay_answers_idle(&mock, seq0);
    assert_replay_answers_idle(&mock, seq1);

    /* Reopening TX still rejects prior sequences and replays its own frames. */
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);
    assert_replay_answers_idle(&mock, seq0);
    assert_replay_answers_idle(&mock, seq1);

    int pkts_before = mock.audio_tx_packets;
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                20, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    wait_for_tx_packets(&mock, pkts_before + 2);
    TEST_ASSERT(mock.audio_tx_packets == pkts_before + 2);

    uint16_t new_seq0 = (uint16_t)mock.audio_tx_sequences[pkts_before];
    uint16_t new_seq1 = (uint16_t)mock.audio_tx_sequences[pkts_before + 1];
    assert_replay_replays_audio(&mock, new_seq0, ICOM_NETWORK_AUDIO_MAX_PAYLOAD);
    assert_replay_replays_audio(&mock, new_seq1,
                                (int)sizeof(frame) - ICOM_NETWORK_AUDIO_MAX_PAYLOAD);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

struct tx_close_context
{
    RIG *rig;
    rig_stream_t *stream;
    int result;
};

static void *close_tx_stream(void *arg)
{
    struct tx_close_context *ctx = arg;

    ctx->result = rig_stream_close(ctx->rig, ctx->stream);
    return NULL;
}

static void test_tx_overlap_reopen_discards_old_replay_history(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    rig_stream_t *rx = NULL;
    rig_stream_t *old_tx = NULL;
    rig_stream_t *new_tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &old_tx) == RIG_OK);

    int16_t frame[960];

    for (size_t i = 0; i < 960; i++)
    {
        frame[i] = 1000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, old_tx, frame, sizeof(frame), &written,
                                20, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    wait_for_tx_packets(&mock, 2);
    TEST_ASSERT(mock.audio_tx_packets == 2);

    uint16_t old_seq0 = (uint16_t)mock.audio_tx_sequences[0];
    uint16_t old_seq1 = (uint16_t)mock.audio_tx_sequences[1];

    /* Hold old_tx before its backend teardown so a replacement TX stream can
     * open concurrently (overlapping audio_tx_users 1 -> 2 -> 1). */
    struct rig_stream_state *state = STATE(rig)->stream_state;
    pthread_mutex_lock(&state->stream_mutex);
    old_tx->in_use++;
    pthread_mutex_unlock(&state->stream_mutex);

    struct tx_close_context ctx = { rig, old_tx, -999 };
    pthread_t thread;
    TEST_ASSERT(pthread_create(&thread, NULL, close_tx_stream, &ctx) == 0);

    int closing = 0;

    for (int i = 0; i < 200 && !closing; i++)
    {
        pthread_mutex_lock(&old_tx->ringbuf.lock);
        closing = old_tx->ringbuf.closing;
        pthread_mutex_unlock(&old_tx->ringbuf.lock);

        if (!closing) { usleep(1000); }
    }

    TEST_ASSERT(closing);

    /* Replacement TX opens while old_tx is still closing. */
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &new_tx) == RIG_OK);

    /* Old TX sequences must already be evicted. */
    assert_replay_answers_idle(&mock, old_seq0);
    assert_replay_answers_idle(&mock, old_seq1);

    /* Send a frame on new_tx before old_tx finishes teardown. */
    int pkts_before = mock.audio_tx_packets;
    TEST_CHECK(rig_stream_write(rig, new_tx, frame, sizeof(frame), &written,
                                20, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    wait_for_tx_packets(&mock, pkts_before + 2);
    TEST_ASSERT(mock.audio_tx_packets == pkts_before + 2);

    uint16_t new_seq0 = (uint16_t)mock.audio_tx_sequences[pkts_before];
    uint16_t new_seq1 = (uint16_t)mock.audio_tx_sequences[pkts_before + 1];

    /* Release old_tx teardown: it must neither resurrect old history nor wipe
     * new_tx's live replay history. */
    pthread_mutex_lock(&state->stream_mutex);
    old_tx->in_use--;
    pthread_cond_broadcast(&state->stream_idle);
    pthread_mutex_unlock(&state->stream_mutex);
    pthread_join(thread, NULL);
    TEST_CHECK(ctx.result == RIG_OK);

    assert_replay_answers_idle(&mock, old_seq0);
    assert_replay_answers_idle(&mock, old_seq1);
    assert_replay_replays_audio(&mock, new_seq0, ICOM_NETWORK_AUDIO_MAX_PAYLOAD);
    assert_replay_replays_audio(&mock, new_seq1,
                                (int)sizeof(frame) - ICOM_NETWORK_AUDIO_MAX_PAYLOAD);

    TEST_CHECK(rig_stream_close(rig, new_tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_terminal_failure_discards_replay_history(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_liveness_timeout=1000");
    TEST_ASSERT(rig != NULL);

    rig_stream_t *rx = NULL;
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);

    int16_t frame[960];

    for (size_t i = 0; i < 960; i++)
    {
        frame[i] = 1000;
    }

    size_t written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                20, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    wait_for_tx_packets(&mock, 2);
    TEST_ASSERT(mock.audio_tx_packets == 2);

    uint16_t seq0 = (uint16_t)mock.audio_tx_sequences[0];
    uint16_t seq1 = (uint16_t)mock.audio_tx_sequences[1];
    assert_replay_replays_audio(&mock, seq0, ICOM_NETWORK_AUDIO_MAX_PAYLOAD);

    /* Silence CI-V so the session liveness watchdog marks the session lost
     * while the TX handle is still open. */
    mock.civ_silent = 1;

    int failed = 0;

    for (int i = 0; i < 200; i++)
    {
        size_t w = 0;
        int ret = rig_stream_write(rig, tx, frame, sizeof(int16_t), &w, 0, NULL);

        if (ret == -RIG_EIO)
        {
            failed = 1;
            break;
        }

        usleep(10 * 1000);
    }

    TEST_ASSERT(failed);

    /* Even before rig_stream_close(), both prior sequences must answer IDLE
     * rather than replay audio from the failed TX stream. */
    assert_replay_answers_idle(&mock, seq0);
    assert_replay_answers_idle(&mock, seq1);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_close_discards_partial_frame(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    for (int attempt = 0; attempt < 3; attempt++)
    {
        rig_stream_t *tx = NULL;
        TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK);

        int16_t sample = 1000;
        size_t written = 0;
        TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                    20, NULL) == RIG_OK);
        TEST_CHECK(written == sizeof(sample));

        /* Wait until the TX worker has actually dequeued the partial frame
         * into its frame buffer and is waiting for the remaining bytes. */
        TEST_ASSERT(wait_for_ring_empty(tx));

        /* Hold teardown before icom_network_stream_close() so ringbuf.closing
         * wakes the worker while st->running is still 1, and hold past the
         * 100 ms underrun deadline to prove no padded frame is emitted. */
        struct rig_stream_state *state = STATE(rig)->stream_state;
        pthread_mutex_lock(&state->stream_mutex);
        tx->in_use++;
        pthread_mutex_unlock(&state->stream_mutex);

        struct tx_close_context ctx = { rig, tx, -999 };
        pthread_t thread;
        TEST_ASSERT(pthread_create(&thread, NULL, close_tx_stream, &ctx) == 0);

        int closing = 0;

        for (int i = 0; i < 200 && !closing; i++)
        {
            pthread_mutex_lock(&tx->ringbuf.lock);
            closing = tx->ringbuf.closing;
            pthread_mutex_unlock(&tx->ringbuf.lock);

            if (!closing) { usleep(1000); }
        }

        TEST_ASSERT(closing);
        usleep(120 * 1000);
        TEST_CHECK(mock.audio_tx_bytes == 0);

        pthread_mutex_lock(&state->stream_mutex);
        tx->in_use--;
        pthread_cond_broadcast(&state->stream_idle);
        pthread_mutex_unlock(&state->stream_mutex);

        pthread_join(thread, NULL);
        TEST_CHECK(ctx.result == RIG_OK);
    }

    TEST_CHECK(mock.audio_tx_bytes == 0);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_failure_discards_partial_frame(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);

    for (int attempt = 0; attempt < 2; attempt++)
    {
        rig_stream_t *tx = NULL;
        TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK);

        int16_t sample = 1000;
        size_t written = 0;
        TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                    20, NULL) == RIG_OK);
        TEST_CHECK(written == sizeof(sample));

        /* Confirm the worker owns the partial frame before failing the stream. */
        TEST_ASSERT(wait_for_ring_empty(tx));

        stream_mark_failed(tx, RIG_COMM_REASON_SOCKET_ERROR);
        usleep(120 * 1000);
        TEST_CHECK(mock.audio_tx_bytes == 0);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    }

    TEST_CHECK(mock.audio_tx_bytes == 0);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static int wait_for_session_invalid(struct icom_network_session *session,
                                    int timeout_ms)
{
    for (int i = 0; i < timeout_ms; i++)
    {
        if (!icom_network_session_is_valid(session))
        {
            return 1;
        }

        hl_usleep(1000);
    }

    return 0;
}

static int wait_for_ring_closing(struct rig_stream *stream)
{
    for (int i = 0; i < 500; i++)
    {
        int closing;

        pthread_mutex_lock(&stream->ringbuf.lock);
        closing = stream->ringbuf.closing;
        pthread_mutex_unlock(&stream->ringbuf.lock);

        if (closing)
        {
            return 1;
        }

        hl_usleep(1000);
    }

    return 0;
}

static int wait_for_tx_packets_and_bytes(struct mock_server *mock,
        int want_packets, int want_bytes)
{
    for (int i = 0; i < 2000; i++)
    {
        if (mock->audio_tx_packets >= want_packets
                && mock->audio_tx_bytes >= want_bytes)
        {
            return 1;
        }

        hl_usleep(1000);
    }

    return 0;
}

/* Stop at the unlocked retry checkpoint of a 1364 + 556 byte frame. The
 * worker's clock only advances when the test releases the second fragment. */
struct tx_retry_gate
{
    HAMLIB_ATOMIC int waiting;
    HAMLIB_ATOMIC int release;
    int timed_out;
    int attempts;
    int fail_first;
    int64_t now;
    int advance_ms;
    uint16_t sequence;
};

static int64_t tx_retry_now(void *ctx)
{
    return ((struct tx_retry_gate *)ctx)->now;
}

static int block_second_fragment(void *ctx, const uint8_t *packet,
                                 size_t length)
{
    struct tx_retry_gate *gate = ctx;
    (void)length;

    gate->attempts++;

    if (gate->attempts == 1 && gate->fail_first) { return TEST_HARD_SOCKET_ERROR; }

    if (gate->attempts != 2) { return 0; }

    gate->sequence = icom_network_get_le16(packet + ICOM_NETWORK_OFF_SEQUENCE);
    return TEST_WOULD_BLOCK;
}

static void hold_tx_retry(void *ctx)
{
    struct tx_retry_gate *gate = ctx;
    int64_t watchdog = icom_network_now_ms() + 10000;

    gate->waiting = 1;

    while (!gate->release && icom_network_now_ms() < watchdog)
    {
        hl_usleep(1000);
    }

    if (!gate->release) { gate->timed_out = 1; }

    gate->now += gate->advance_ms;
}

enum retry_outcome
{
    RETRY_RECOVER, RETRY_EXPIRE, RETRY_CLOSE, RETRY_FAIL, RETRY_REPLACE,
    RETRY_AFTER_LOSS, RETRY_LEAD_EXPIRE
};

static void check_tx_retry(enum retry_outcome outcome)
{
    struct mock_server mock;
    struct tx_retry_gate gate =
    {
        .advance_ms = outcome == RETRY_EXPIRE ? 10 : 1,
        .fail_first = outcome == RETRY_AFTER_LOSS
    };
    struct icom_network_tx_test_io io =
    {
        .ctx = &gate,
        .now = tx_retry_now,
        .error = block_second_fragment,
        .wait = hold_tx_retry
    };
    uint8_t frame[1920] = { 0x53 };
    const size_t first = ICOM_NETWORK_AUDIO_MAX_PAYLOAD;
    rig_stream_t *tx = NULL, *rx = NULL, *replacement = NULL;
    size_t written = 0;
    pthread_t closer;
    int pinned = 0, started = 0;

    frame[sizeof(frame) - 1] = 0x27;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, outcome == RETRY_LEAD_EXPIRE
                                 ? "net_tx_lead_ms=100" : NULL);
    TEST_ASSERT(rig != NULL);
    struct rig_stream_state *state = STATE(rig)->stream_state;
    struct icom_network_session *session =
        ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &rx) == RIG_OK);
    check_fresh_read(rig, rx, mock_audio);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);
    struct tx_close_context close_ctx = { rig, tx, -999 };
    icom_network_session_test_tx_io(session, &io);
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));

    for (int i = 0; i < 5000 && !gate.waiting; i++) { hl_usleep(1000); }

    if (!TEST_CHECK(gate.waiting)
            || (!gate.fail_first && !TEST_CHECK(wait_for_tx_packets_and_bytes(
                        &mock, 1, first))))
    {
        goto finish;
    }

    /* Fragment two starts 682 samples into 48 kHz PCM. Hold it beyond its
     * 14 ms playout deadline while the injected socket clock advances 1 ms. */
    int64_t release_after = icom_network_now_ms() + 15;
    int pending = gate.fail_first ? -RIG_EIO : -RIG_ETIMEOUT;
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == pending);
    TEST_CHECK(rig_stream_drain(rig, tx, 20) == pending);

    if (outcome == RETRY_FAIL)
    {
        stream_mark_failed(tx, RIG_COMM_REASON_SOCKET_ERROR);
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    }
    else if (outcome == RETRY_CLOSE || outcome == RETRY_REPLACE)
    {
        /* Keep backend close from stopping the worker on our behalf. */
        pthread_mutex_lock(&state->stream_mutex);
        tx->in_use++;
        pinned = 1;
        pthread_mutex_unlock(&state->stream_mutex);
        started = pthread_create(&closer, NULL, close_tx_stream, &close_ctx) == 0;

        if (!TEST_CHECK(started) || !TEST_CHECK(wait_for_ring_closing(tx)))
        {
            goto finish;
        }

        TEST_CHECK(rig->caps->stream_drain(rig, tx, 0) == -RIG_ENAVAIL);
    }

    if (outcome == RETRY_REPLACE)
    {
        icom_network_session_test_tx_io(session, NULL);

        if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                    RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                    &replacement) == RIG_OK)) { goto finish; }

        TEST_CHECK(rig_stream_write(rig, replacement, frame, sizeof(frame),
                                    &written, 0, NULL) == RIG_OK);
        TEST_CHECK(written == sizeof(frame));
        TEST_CHECK(rig_stream_drain(rig, replacement, 2000) == RIG_OK);
        TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 3,
                first + sizeof(frame)));
    }

    if (outcome == RETRY_LEAD_EXPIRE)
    {
        while (icom_network_now_ms() < release_after) { hl_usleep(1000); }
    }

    gate.release = 1;

    if (gate.fail_first)
    {
        TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 1, sizeof(frame) - first));
        TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    }
    else if (outcome == RETRY_RECOVER || outcome == RETRY_EXPIRE
             || outcome == RETRY_LEAD_EXPIRE)
    {
        int expected = outcome == RETRY_RECOVER ? RIG_OK : -RIG_EIO;
        TEST_CHECK(rig_stream_drain(rig, tx, 2000) == expected);
    }
    else if (outcome != RETRY_REPLACE)
    {
        /* Until the worker retires this sequence, requests get no reply. */
        int64_t deadline = icom_network_now_ms() + 3000;

        int before = mock.audio_idle_count;

        while (mock.audio_idle_count == before && icom_network_now_ms() < deadline)
        {
            if (!mock.ask_audio_retransmit)
            {
                mock_request_audio_replay(&mock, gate.sequence);
            }

            hl_usleep(1000);
        }

        TEST_CHECK(mock.audio_idle_count > before);
        TEST_CHECK(mock.audio_idle_sequence == gate.sequence);
    }

finish:
    gate.release = 1;

    if (pinned)
    {
        pthread_mutex_lock(&state->stream_mutex);
        tx->in_use--;
        pthread_cond_broadcast(&state->stream_idle);
        pthread_mutex_unlock(&state->stream_mutex);
    }

    if (started)
    {
        pthread_join(closer, NULL);
        TEST_CHECK(close_ctx.result == RIG_OK);
    }
    else
    {
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    }

    TEST_CHECK(!gate.timed_out);
    TEST_CHECK(gate.attempts == (outcome == RETRY_RECOVER
                                 || gate.fail_first ? 3 : 2));

    if (outcome == RETRY_RECOVER)
    {
        TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 2, sizeof(frame)));
        TEST_CHECK(mock.audio_tx_packets == 2);

        if (TEST_CHECK(mock.tx_audio_length[0] == first)
                && TEST_CHECK(mock.tx_audio_length[1] == sizeof(frame) - first))
        {
            TEST_CHECK(memcmp(mock.tx_audio[0], frame, first) == 0);
            TEST_CHECK(memcmp(mock.tx_audio[1], frame + first,
                              sizeof(frame) - first) == 0);
        }
    }
    else if (replacement)
    {
        TEST_CHECK(mock.audio_tx_packets == 3);
        TEST_CHECK(mock.audio_tx_sequences[1] == (uint16_t)(gate.sequence + 1));
        assert_replay_answers_idle(&mock, gate.sequence);
        assert_replay_replays_audio(&mock, mock.audio_tx_sequences[1], first);
        TEST_CHECK(rig_stream_close(rig, replacement) == RIG_OK);
    }
    else
    {
        TEST_CHECK(mock.audio_tx_packets == 1);
    }

    TEST_CHECK(icom_network_session_is_valid(session));
    const uint16_t next[] = { 1 };
    uint8_t expected[16] = { 0 };

    for (size_t i = 0; i < sizeof(expected); i += 2) { expected[i] = 1; }

    script_audio(&mock, next, 1);
    check_fresh_read(rig, rx, expected);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_retry_drain(void)
{
    TEST_CASE("recover before deadline");
    check_tx_retry(RETRY_RECOVER);
    TEST_CASE("expire at deadline");
    check_tx_retry(RETRY_EXPIRE);
    TEST_CASE("sender lead expires during socket retry");
    check_tx_retry(RETRY_LEAD_EXPIRE);
    TEST_CASE("prior fragment failed");
    check_tx_retry(RETRY_AFTER_LOSS);
}

static void test_tx_retry_retirement(void)
{
    TEST_CASE("close");
    check_tx_retry(RETRY_CLOSE);
    TEST_CASE("failure");
    check_tx_retry(RETRY_FAIL);
    TEST_CASE("overlapping reopen");
    check_tx_retry(RETRY_REPLACE);
}

/* Resume a pending datagram only after the replacement transport has
 * completed its handshake. The old worker must observe the original loss. */
static void test_tx_retry_reconnect(void)
{
    struct mock_server mock;
    struct tx_retry_gate gate = { 0 };
    struct icom_network_tx_test_io io = { &gate, tx_retry_now,
        block_second_fragment, hold_tx_retry
    };
    struct rig_stream_stats stats;
    uint8_t frame[1920] = { 0x12 };
    rig_stream_t *tx = NULL;
    size_t written;
    int recovered = 0;

    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_auto_reconnect=1");
    TEST_ASSERT(rig != NULL);
    struct icom_network_session *session =
        ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    unsigned generation = icom_network_session_generation(session);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);
    icom_network_session_test_tx_io(session, &io);
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));

    for (int i = 0; i < 5000 && !gate.waiting; i++) { hl_usleep(1000); }

    if (TEST_CHECK(gate.waiting)
            && TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 1,
                    ICOM_NETWORK_AUDIO_MAX_PAYLOAD)))
    {
        mock.announce_disconnect = 1;
        int64_t end = icom_network_now_ms() + 8000;

        while (icom_network_now_ms() < end)
        {
            if (icom_network_session_generation(session) != generation
                    && icom_network_session_is_valid(session)
                    && rig_comm_status_load(STATE(rig)) == RIG_COMM_STATUS_OK)
            {
                recovered = 1;
                break;
            }

            hl_usleep(10000);
        }
    }

    TEST_CHECK(recovered);
    gate.release = 1;

    for (int i = 0; i < 3000 && !stream_is_failed(tx); i++) { hl_usleep(1000); }

    TEST_CHECK(stream_is_failed(tx));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_PEER_DISCONNECT);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(!gate.timed_out && gate.attempts == 2);
    icom_network_session_test_tx_io(session, NULL);

    if (recovered && TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK))
    {
        frame[0]++;
        TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                    0, NULL) == RIG_OK);
        TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
        TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 3,
                ICOM_NETWORK_AUDIO_MAX_PAYLOAD + sizeof(frame)));
        TEST_CHECK(mock.audio_tx_packets == 3);
        TEST_CHECK(mock.tx_datagram[1][0x18] == frame[0]);
        assert_replay_replays_audio(&mock, mock.audio_tx_sequences[1],
                                    ICOM_NETWORK_AUDIO_MAX_PAYLOAD);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    }

    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

struct tx_drain_wait_context
{
    RIG *rig;
    rig_stream_t *stream;
    int timeout_ms;
    int result;
    HAMLIB_ATOMIC int done;
};

static void *drain_tx_stream_async(void *arg)
{
    struct tx_drain_wait_context *ctx = arg;

    ctx->result = rig_stream_drain(ctx->rig, ctx->stream, ctx->timeout_ms);
    ctx->done = 1;
    return NULL;
}

/* An idle TX stream must report -RIG_EIO from rig_stream_drain() once the
 * session ends, without waiting for the TX worker to wake, while leaving RX
 * drain unchanged. */
static void test_drain_reports_session_loss_when_idle(void)
{
    struct mock_server mock;
    struct icom_network_session *session;
    struct rig_stream_stats stats;
    rig_stream_t *rx = NULL;
    rig_stream_t *tx = NULL;
    uint8_t frame[1920] = { 0 };
    uint8_t rx_buf[64];
    size_t written = 0;
    size_t rx_read = 0;

    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, NULL);
    TEST_ASSERT(rig != NULL);
    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);
    /* Drain the initial mock_audio packet so the RX ring starts empty. */
    TEST_ASSERT(rig_stream_read(rig, rx, rx_buf, sizeof(rx_buf), &rx_read,
                                1000, NULL) == RIG_OK);
    TEST_ASSERT(rx_read > 0);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);

    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);

    mock.announce_disconnect = 1;
    TEST_ASSERT(wait_for_session_invalid(session, 2000));

    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_PEER_DISCONNECT);

    written = 99;
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == -RIG_EIO);
    TEST_CHECK(written == 0);
    TEST_CHECK(rig_stream_drain(rig, rx, 0) == RIG_OK);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

/* A zero-timeout drain with a frame held in flight by the worker must return
 * -RIG_EIO rather than -RIG_ETIMEOUT once the session is lost. */
static void test_drain_reports_session_loss_with_inflight_frame(void)
{
    struct mock_server mock;
    struct tx_frame_gate gate = { PTHREAD_MUTEX_INITIALIZER, 0 };
    enum rig_debug_level_e saved_level;
    struct icom_network_session *session;
    struct rig_stream_stats stats;
    rig_stream_t *tx = NULL;
    RIG *rig = NULL;
    int16_t sample = 1000;
    size_t written = 0;
    int gate_locked = 0;

    rig_get_debug(&saved_level);
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(gate_partial_frame, &gate);
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    pthread_mutex_lock(&gate.release);
    gate_locked = 1;
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));

    if (!wait_for_partial_frame(&gate)) { goto done; }

    /* Avoid blocking session threads on rig_debug()'s global mutex while the
     * TX worker is parked inside gate_partial_frame(). */
    rig_set_debug(RIG_DEBUG_NONE);

    mock.announce_disconnect = 1;

    if (!TEST_CHECK(wait_for_session_invalid(session, 2000))) { goto done; }

    /* Worker is held in the gate and has not published the failure yet. */
    TEST_CHECK(!stream_is_failed(tx));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    TEST_CHECK(stream_is_failed(tx));
    TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_PEER_DISCONNECT);

done:

    if (gate_locked) { pthread_mutex_unlock(&gate.release); }

    if (tx != NULL) { TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK); }

    TEST_CHECK(mock.audio_tx_bytes == 0);

    if (rig != NULL)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
    rig_set_debug_callback(NULL, NULL);
    rig_set_debug(saved_level);
    pthread_mutex_destroy(&gate.release);
}

/* Concurrent close must keep precedence (-RIG_ENAVAIL) over session loss
 * (-RIG_EIO) during TX drain. */
static void test_drain_close_takes_precedence_over_session_loss(void)
{
    struct mock_server mock;
    struct icom_network_session *session;
    struct rig_stream_state *state = NULL;
    rig_stream_t *tx = NULL;
    RIG *rig = NULL;
    uint8_t frame[1920] = { 0 };
    size_t written = 0;
    struct tx_close_context ctx = { NULL, NULL, -999 };
    pthread_t thread;
    int held_in_use = 0;
    int thread_started = 0;

    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);

    state = STATE(rig)->stream_state;
    pthread_mutex_lock(&state->stream_mutex);
    tx->in_use++;
    held_in_use = 1;
    pthread_mutex_unlock(&state->stream_mutex);

    ctx.rig = rig;
    ctx.stream = tx;

    if (!TEST_CHECK(pthread_create(&thread, NULL, close_tx_stream,
                                   &ctx) == 0))
    {
        goto done;
    }

    thread_started = 1;

    if (!TEST_CHECK(wait_for_ring_closing(tx))) { goto done; }

    mock.announce_disconnect = 1;

    if (!TEST_CHECK(wait_for_session_invalid(session, 2000))) { goto done; }

    TEST_CHECK(rig->caps->stream_drain(rig, tx, 0) == -RIG_ENAVAIL);

done:

    if (held_in_use)
    {
        pthread_mutex_lock(&state->stream_mutex);
        tx->in_use--;
        pthread_cond_broadcast(&state->stream_idle);
        pthread_mutex_unlock(&state->stream_mutex);
    }

    if (thread_started)
    {
        pthread_join(thread, NULL);
        TEST_CHECK(ctx.result == RIG_OK);
    }
    else if (tx != NULL)
    {
        (void)rig_stream_close(rig, tx);
    }

    if (rig != NULL)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
}

/* Session loss occurring while rig_stream_drain() is already waiting on an
 * in-flight frame must wake the drain promptly with -RIG_EIO rather than
 * waiting out the full deadline and returning -RIG_ETIMEOUT. */
static void test_drain_wakes_on_mid_wait_session_loss(void)
{
    struct mock_server mock;
    struct tx_frame_gate gate = { PTHREAD_MUTEX_INITIALIZER, 0 };
    enum rig_debug_level_e saved_level;
    struct icom_network_session *session;
    struct rig_stream_stats stats;
    struct rig_stream_state *state;
    rig_stream_t *tx = NULL;
    RIG *rig = NULL;
    int16_t sample = 1000;
    size_t written = 0;
    struct tx_drain_wait_context drain_ctx = { NULL, NULL, 5000, -999, 0 };
    pthread_t drain_thread;
    int gate_locked = 0;
    int thread_started = 0;

    rig_get_debug(&saved_level);
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(gate_partial_frame, &gate);
    mock_start(&mock);
    rig = open_against_mock(&mock, NULL);

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    state = STATE(rig)->stream_state;

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    pthread_mutex_lock(&gate.release);
    gate_locked = 1;
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));

    if (!wait_for_partial_frame(&gate)) { goto done; }

    rig_set_debug(RIG_DEBUG_NONE);

    drain_ctx.rig = rig;
    drain_ctx.stream = tx;

    if (!TEST_CHECK(pthread_create(&drain_thread, NULL,
                                   drain_tx_stream_async, &drain_ctx) == 0))
    {
        goto done;
    }

    thread_started = 1;

    int in_drain = 0;

    for (int i = 0; i < 500 && !in_drain && !drain_ctx.done; i++)
    {
        pthread_mutex_lock(&state->stream_mutex);
        in_drain = tx->in_use > 0;
        pthread_mutex_unlock(&state->stream_mutex);

        if (!in_drain && !drain_ctx.done) { hl_usleep(1000); }
    }

    if (!TEST_CHECK(in_drain && !drain_ctx.done)) { goto done; }

    /* Let the drain enter its wait loop past the entry session check. */
    hl_usleep(30000);

    if (!TEST_CHECK(!drain_ctx.done && !stream_is_failed(tx))) { goto done; }

    mock.announce_disconnect = 1;

    if (!TEST_CHECK(wait_for_session_invalid(session, 2000))) { goto done; }

    pthread_join(drain_thread, NULL);
    thread_started = 0;
    TEST_CHECK(drain_ctx.result == -RIG_EIO);
    TEST_CHECK(stream_is_failed(tx));
    TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_PEER_DISCONNECT);

done:

    if (thread_started) { pthread_join(drain_thread, NULL); }

    if (gate_locked) { pthread_mutex_unlock(&gate.release); }

    if (tx != NULL) { TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK); }

    TEST_CHECK(mock.audio_tx_bytes == 0);

    if (rig != NULL)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
    rig_set_debug_callback(NULL, NULL);
    rig_set_debug(saved_level);
    pthread_mutex_destroy(&gate.release);
}

/* After an automatic reconnect establishes a newer healthy session generation,
 * draining a TX stream from the previous generation must report -RIG_EIO with
 * the prior loss reason even before its worker polls session validity. */
static void test_drain_reports_stale_generation_after_reconnect(void)
{
    struct mock_server mock;
    struct tx_frame_gate gate = { PTHREAD_MUTEX_INITIALIZER, 0 };
    enum rig_debug_level_e saved_level;
    struct icom_network_session *session;
    struct rig_stream_stats stats;
    rig_stream_t *tx = NULL;
    RIG *rig = NULL;
    int16_t sample = 1000;
    uint8_t frame[1920] = { 0 };
    size_t written = 0;
    unsigned old_gen;
    int gate_locked = 0;
    int reconnected = 0;

    rig_get_debug(&saved_level);
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(gate_partial_frame, &gate);
    mock_start(&mock);
    rig = open_against_mock(&mock,
                            "net_liveness_timeout=1000,net_auto_reconnect=1");

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    old_gen = icom_network_session_generation(session);

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    pthread_mutex_lock(&gate.release);
    gate_locked = 1;
    TEST_CHECK(rig_stream_write(rig, tx, &sample, sizeof(sample), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(sample));

    if (!wait_for_partial_frame(&gate)) { goto done; }

    rig_set_debug(RIG_DEBUG_NONE);

    /* Drop the link and let background reconnect establish a new generation. */
    mock.go_silent = 1;

    if (!TEST_CHECK(wait_for_session_invalid(session, 6000))) { goto done; }

    mock.go_silent = 0;

    for (int i = 0; i < 150; i++)
    {
        if (rig_comm_status_load(STATE(rig)) == RIG_COMM_STATUS_OK
                && icom_network_session_is_valid(session)
                && icom_network_session_generation(session) != old_gen)
        {
            reconnected = 1;
            break;
        }

        hl_usleep(100000);
    }

    if (!TEST_CHECK(reconnected)) { goto done; }

    /* The session is healthy again on a newer generation, while the gated TX
     * worker has not marked the old stream failed yet. */
    TEST_CHECK(icom_network_session_is_valid(session));
    TEST_CHECK(!stream_is_failed(tx));
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == -RIG_EIO);
    TEST_CHECK(stream_is_failed(tx));
    TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_LINK_TIMEOUT);

    pthread_mutex_unlock(&gate.release);
    gate_locked = 0;
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    tx = NULL;
    TEST_CHECK(mock.audio_tx_bytes == 0);

    /* Reopening a TX stream on the new generation transmits cleanly. */
    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 2, (int)sizeof(frame)));
    TEST_CHECK(mock.audio_tx_packets == 2);
    TEST_CHECK(mock.audio_tx_bytes == (int)sizeof(frame));

done:

    if (gate_locked) { pthread_mutex_unlock(&gate.release); }

    if (tx != NULL) { TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK); }

    if (rig != NULL)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
    rig_set_debug_callback(NULL, NULL);
    rig_set_debug(saved_level);
    pthread_mutex_destroy(&gate.release);
}

struct tx_wait_status_context
{
    RIG *rig;
    rig_stream_t *stream;
    int result;
};

static void *wait_tx_write_status(void *arg)
{
    struct tx_wait_status_context *ctx = arg;
    struct rig_stream_write_status status;

    memset(&status, 0, sizeof(status));
    ctx->result = rig_stream_wait_write_status(ctx->rig, ctx->stream, &status,
        5000);
    return NULL;
}

/* An unrecoverable TX encode failure must mark the TX stream failed, stop the
 * TX worker, wake blocked write-status waiters, reject further writes, and
 * fence prior replay history while leaving the session and duplex RX healthy. */
static void test_tx_encode_failure_fails_stream_and_fences_replay(void)
{
    struct mock_server mock;
    struct icom_network_session *session;
    rig_stream_t *rx = NULL;
    rig_stream_t *tx = NULL;
    RIG *rig = NULL;
    int16_t frame[960];
    int16_t rx_buf[32];
    size_t written = 0;
    size_t rx_read = 0;
    struct tx_wait_status_context wait_ctx = { NULL, NULL, -999 };
    pthread_t wait_thread;
    int wait_started = 0;

    for (size_t i = 0; i < 960; i++)
    {
        frame[i] = 1000;
    }

    mock_start(&mock);
    /* net_tx_codec=2 is PCMU (mu-law), exercising the real codec encode path. */
    rig = open_against_mock(&mock, "net_tx_codec=2");

    if (!TEST_CHECK(rig != NULL)) { goto done; }

    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &rx) == RIG_OK))
    {
        goto done;
    }

    /* Drain the startup mock_audio packet (sequence 0) so the post-failure RX
     * check proves fresh post-failure packets still arrive. */
    if (!TEST_CHECK(rig_stream_read(rig, rx, rx_buf, sizeof(rx_buf), &rx_read,
                                    1000, NULL) == RIG_OK && rx_read > 0))
    {
        goto done;
    }

    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    /* Frame 1 encodes to 960 bytes of mu-law and travels in one packet. */
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);

    if (!TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 1, 960))
            || !TEST_CHECK(mock.audio_tx_packets == 1
                           && mock.audio_tx_bytes == 960))
    {
        goto done;
    }

    uint16_t seq0 = (uint16_t)mock.audio_tx_sequences[0];
    assert_replay_replays_audio(&mock, seq0, 960);
    int pkts_after_replay = mock.audio_tx_packets;
    int bytes_after_replay = mock.audio_tx_bytes;

    wait_ctx.rig = rig;
    wait_ctx.stream = tx;

    if (!TEST_CHECK(pthread_create(&wait_thread, NULL, wait_tx_write_status,
                                   &wait_ctx) == 0))
    {
        goto done;
    }

    wait_started = 1;

    int waiting = 0;

    for (int i = 0; i < 500 && !waiting; i++)
    {
        pthread_mutex_lock(&tx->ringbuf.lock);
        waiting = tx->blocked_waiters > 0;
        pthread_mutex_unlock(&tx->ringbuf.lock);

        if (!waiting) { hl_usleep(1000); }
    }

    if (!TEST_CHECK(waiting)) { goto done; }

    /* Fail encoding of frame 2: the TX stream must transition to failed. */
    icom_network_stream_test_fail_next_tx_encode(tx);
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == -RIG_EIO);

    pthread_join(wait_thread, NULL);
    wait_started = 0;
    TEST_CHECK(wait_ctx.result == -RIG_EIO);
    TEST_CHECK(stream_is_failed(tx));

    /* Subsequent writes must be rejected and no further packets sent. */
    written = 99;
    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == -RIG_EIO);
    TEST_CHECK(written == 0);
    TEST_CHECK(mock.audio_tx_packets == pkts_after_replay);

    /* Worker exit fences replay history before rig_stream_close(): frame 1
     * must answer IDLE instead of replaying audio from the failed TX stream. */
    assert_replay_answers_idle(&mock, seq0);

    /* Session and duplex RX remain healthy: a fresh sequence-1 packet arrives
     * with its distinct sample payload. */
    TEST_CHECK(icom_network_session_is_valid(session));
    memset(rx_buf, 0, sizeof(rx_buf));
    mock.audio_script[0] = 1;
    mock.audio_script_bytes[0] = 16;
    mock.audio_script_count = 1;
    mock.audio_script_go = 1;
    TEST_CHECK(rig_stream_read(rig, rx, rx_buf, sizeof(rx_buf), &rx_read,
                               1000, NULL) == RIG_OK);
    TEST_CHECK(rx_read == 16);
    TEST_CHECK(rx_buf[0] == 1);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    tx = NULL;

    /* Reopening a fresh TX stream succeeds and transmits cleanly. */
    if (!TEST_CHECK(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                &tx) == RIG_OK))
    {
        goto done;
    }

    TEST_CHECK(rig_stream_write(rig, tx, frame, sizeof(frame), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, pkts_after_replay + 1,
            bytes_after_replay + 960));
    TEST_CHECK(mock.audio_tx_packets == pkts_after_replay + 1);

done:

    if (tx != NULL)
    {
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        tx = NULL;
    }

    if (wait_started) { pthread_join(wait_thread, NULL); }

    if (rx != NULL) { TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK); }

    if (rig != NULL)
    {
        rig_close(rig);
        rig_cleanup(rig);
    }

    mock_stop(&mock);
}

/* A receive-side error recorded on the shared audio socket must not poison
 * local TX submission or rig_stream_drain() when send() succeeds. */
static void test_tx_drain_succeeds_despite_audio_socket_receive_error(void)
{
    struct mock_server mock;
    struct icom_network_session *session;
    rig_stream_t *rx = NULL;
    rig_stream_t *tx = NULL;
    uint8_t frame1[1920];
    uint8_t frame2[1920];
    int16_t rx_buf[32];
    size_t written = 0;
    size_t rx_read = 0;
    size_t first = sizeof(mock.tx_audio[0]);
    size_t second = sizeof(frame1) - first;

    for (size_t i = 0; i < sizeof(frame1); i++)
    {
        frame1[i] = (uint8_t)((i * 7u + 0x31u) & 0xffu);
        frame2[i] = (uint8_t)((i * 11u + 0x72u) & 0xffu);
    }

    mock_start(&mock);
    mock.audio_silent_rx = 1;
    RIG *rig = open_against_mock(&mock, "net_liveness_timeout=5000");
    TEST_ASSERT(rig != NULL);
    session = ((struct icom_priv_data *)STATE(rig)->priv)->netsession;

    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &rx) == RIG_OK);
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                            &tx) == RIG_OK);

    icom_network_session_test_fail_socket(session, ICOM_NETWORK_ROLE_AUDIO,
                                          TEST_HARD_SOCKET_ERROR);

    TEST_CHECK(rig_stream_write(rig, tx, frame1, sizeof(frame1), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame1));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);

    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 2, (int)sizeof(frame1)));
    TEST_CHECK(mock.audio_tx_packets == 2);
    TEST_CHECK(mock.audio_tx_bytes == (int)sizeof(frame1));

    if (TEST_CHECK(mock.tx_audio_length[0] == first))
    {
        TEST_CHECK(memcmp(mock.tx_audio[0], frame1, first) == 0);
    }

    if (TEST_CHECK(mock.tx_audio_length[1] == second))
    {
        TEST_CHECK(memcmp(mock.tx_audio[1], frame1 + first, second) == 0);
    }

    /* Confirm inbound audio resumes on the shared socket before sending a
     * second frame and draining cleanly. */
    mock.audio_silent_rx = 0;
    memset(rx_buf, 0, sizeof(rx_buf));
    mock.audio_script[0] = 1;
    mock.audio_script_bytes[0] = 16;
    mock.audio_script_count = 1;
    mock.audio_script_go = 1;
    TEST_CHECK(rig_stream_read(rig, rx, rx_buf, sizeof(rx_buf), &rx_read,
                               1000, NULL) == RIG_OK);
    TEST_CHECK(rx_read == 16);
    TEST_CHECK(rx_buf[0] == 1);

    written = 0;
    TEST_CHECK(rig_stream_write(rig, tx, frame2, sizeof(frame2), &written,
                                0, NULL) == RIG_OK);
    TEST_CHECK(written == sizeof(frame2));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 4,
            (int)(sizeof(frame1) + sizeof(frame2))));
    TEST_CHECK(mock.audio_tx_packets == 4);
    TEST_CHECK(mock.audio_tx_bytes == (int)(sizeof(frame1) + sizeof(frame2)));

    if (TEST_CHECK(mock.tx_audio_length[2] == first))
    {
        TEST_CHECK(memcmp(mock.tx_audio[2], frame2, first) == 0);
    }

    if (TEST_CHECK(mock.tx_audio_length[3] == second))
    {
        TEST_CHECK(memcmp(mock.tx_audio[3], frame2 + first, second) == 0);
    }

    TEST_CHECK(icom_network_session_is_valid(session));

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_lead_fragment_deadline(void)
{
    /* A 1364-byte first datagram leaves sample 682 as the first sample
     * still needed by the radio, even though the frame ends at 20 ms. */
    struct stream_tx_lead fragment = { .lead_ms = 100 };
    TEST_CHECK(stream_tx_lead_wait(&fragment, 2000, 48000, 960) == 0);
    stream_tx_lead_admitted(&fragment, 2000);
    TEST_CHECK(stream_tx_lead_wait_range(&fragment, 2013, 48000, 682, 960) == 0);
    TEST_CHECK(stream_tx_lead_wait_range(&fragment, 2014, 48000, 682, 960) == -1);
    TEST_CHECK(fragment.frames == 0);
}

static void test_tx_lead_segment_boundaries(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=100");
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);
    const struct rig_stream_write_info end = { .flags = RIG_STREAM_TIME_FLAG_EOB };
    int16_t pcm[480] = {0};

    /* End the first segment locally, the second by EOB. A passive drain
     * alone leaves the third open, so its late continuation must fail. */
    for (int i = 0; i < 4; ++i)
    {
        size_t written = 0;
        pcm[0] = (int16_t)(i + 1);
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 1000,
                                     i == 1 ? &end : NULL) == RIG_OK);
        TEST_ASSERT(written == sizeof(pcm));
        if (i == 3)
        {
            TEST_CHECK(rig_stream_drain(rig, tx, 2000) == -RIG_EIO);
            break;
        }

        int rc = i == 0 ? rig_stream_drain(rig, tx, 2000)
                 : stream_drain_passive(rig, tx, 2000);
        TEST_ASSERT(rc == RIG_OK);
        TEST_ASSERT(wait_for_tx_packets_and_bytes(&mock, i + 1,
                    (i + 1) * (int)sizeof(pcm)));
        TEST_ASSERT(mock.tx_audio_length[i] == sizeof(pcm));
        TEST_CHECK(memcmp(mock.tx_audio[i], pcm, sizeof(pcm)) == 0);

        /* The 10 ms of audio has already reached the mock. Advance past
         * its playout window even if the worker was slow to start. */
        int64_t after = icom_network_now_ms() + 20;
        while (icom_network_now_ms() < after) { hl_usleep(1000); }
    }

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_lead_partial_tail(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=100");
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);
    /* Changing the next stream's configuration cannot change this generation. */
    TEST_ASSERT(rig_set_conf(rig, TOK_NET_TX_LEAD_MS, "0") == RIG_OK);
    int16_t pcm[4801];
    for (int i = 0; i < 4801; ++i) { pcm[i] = (int16_t)i; }
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 100, NULL) == RIG_OK);
    TEST_ASSERT(written == sizeof(pcm));
    TEST_ASSERT(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 1, sizeof(pcm)));
    TEST_CHECK(mock.audio_tx_bytes == (int)sizeof(pcm));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

struct tx_lead_stall_ctx
{
    int64_t now;
    int stall_calls;
    int calls;
};

static int64_t tx_lead_stall_now(void *ctx)
{
    return ((struct tx_lead_stall_ctx *)ctx)->now;
}

static int tx_lead_stall_error(void *ctx, const uint8_t *packet, size_t length)
{
    struct tx_lead_stall_ctx *s = ctx;
    (void)packet;
    (void)length;
    s->calls++;
    /* Return EAGAIN across two 10 ms retry windows on frame 8 (after 140 ms
     * of pre-admitted audio so the real lead deadline has ample CI margin),
     * then succeed. */
    if (s->calls >= 15 && s->stall_calls < 3)
    {
        s->stall_calls++;
        return TEST_WOULD_BLOCK;
    }
    return 0;
}

static void tx_lead_stall_wait(void *ctx)
{
    struct tx_lead_stall_ctx *s = ctx;
    /* Advance the injected socket retry clock by 10 ms to force -RIG_ETIMEOUT
     * out of icom_network_audio_tx_send() while real lead deadline has margin. */
    s->now += 10;
}

static void test_tx_lead_retries_transient_stall_within_deadline(void)
{
    struct mock_server mock;
    struct tx_lead_stall_ctx stall = { 0 };
    struct icom_network_tx_test_io io =
    {
        .ctx = &stall,
        .now = tx_lead_stall_now,
        .error = tx_lead_stall_error,
        .wait = tx_lead_stall_wait
    };
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=200");
    TEST_ASSERT(rig != NULL);
    struct icom_network_session *session =
        ((struct icom_priv_data *)STATE(rig)->priv)->netsession;
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);
    icom_network_session_test_tx_io(session, &io);

    int16_t pcm[8 * 960];
    memset(pcm, 0x33, sizeof(pcm));
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 500, NULL) == RIG_OK);
    TEST_ASSERT(written == sizeof(pcm));
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(stall.stall_calls == 3);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 16, sizeof(pcm)));
    TEST_CHECK(mock.audio_tx_bytes == (int)sizeof(pcm));

    icom_network_session_test_tx_io(session, NULL);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_lead_unaligned_writes_no_spurious_underruns(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=200");
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);

    /* Prefill 160 ms (8 full 960-sample wire frames) under a 200 ms lead, then
     * write 10 non-960-aligned blocks of 1024 samples (21.33 ms each). Short
     * inter-write pauses (5 ms, ~15.6 ms on Windows's default timer tick)
     * exercise partial-frame waits while staying ahead of real time on loaded
     * CI runners. */
    int16_t prefill[8 * 960];
    int16_t block[1024];
    memset(prefill, 0x11, sizeof(prefill));
    memset(block, 0x22, sizeof(block));
    size_t written = 0;
    size_t total_bytes = sizeof(prefill);
    TEST_ASSERT(rig_stream_write(rig, tx, prefill, sizeof(prefill), &written, 500, NULL) == RIG_OK);
    TEST_ASSERT(written == sizeof(prefill));

    for (int i = 0; i < 10; ++i)
    {
        if (i > 0) { hl_usleep(5000); }
        TEST_ASSERT(rig_stream_write(rig, tx, block, sizeof(block), &written, 500, NULL) == RIG_OK);
        TEST_ASSERT(written == sizeof(block));
        total_bytes += sizeof(block);
    }

    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.underruns == 0);
    TEST_MSG("expected 0 underruns, got %u", stats.underruns);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 1, total_bytes));
    TEST_CHECK(mock.audio_tx_bytes == (int)total_bytes);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_lead_mute_unmute_restarts_segment(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=100");
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);

    int16_t burst[960];
    memset(burst, 0x44, sizeof(burst));
    size_t written = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, burst, sizeof(burst), &written, 500, NULL) == RIG_OK);
    TEST_ASSERT(wait_for_tx_packets_and_bytes(&mock, 2, sizeof(burst)));

    TEST_ASSERT(rig_stream_mute(rig, tx) == RIG_OK);
    /* Exceed both the 20 ms burst playout and the worker's 100 ms idle poll
     * timeout with generous margin so muted state is observed before unmute. */
    hl_usleep(250000);
    TEST_ASSERT(rig_stream_unmute(rig, tx) == RIG_OK);

    TEST_ASSERT(rig_stream_write(rig, tx, burst, sizeof(burst), &written, 500, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 4, 2 * sizeof(burst)));

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

static void test_tx_lead_replenishment_pacing(void)
{
    struct mock_server mock;
    mock_start(&mock);
    RIG *rig = open_against_mock(&mock, "net_tx_lead_ms=200");
    TEST_ASSERT(rig != NULL);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(stream_open(rig, RIG_STREAM_TYPE_AUDIO_TX,
                            RIG_STREAM_FORMAT_PCM_S16, 48000, 1, &tx) == RIG_OK);

    /* 220 ms (11 x 20 ms frames) with 200 ms lead: first 10 frames burst at
     * t=0, 11th frame must wait ~20 ms before emission while keeping 180 ms
     * of deadline headroom. */
    int16_t pcm[11 * 960];
    memset(pcm, 0x55, sizeof(pcm));
    size_t written = 0;
    int64_t t0 = icom_network_now_ms();
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 500, NULL) == RIG_OK);
    TEST_ASSERT(written == sizeof(pcm));
    TEST_ASSERT(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    int64_t elapsed = icom_network_now_ms() - t0;
    TEST_CHECK(elapsed >= 15);
    TEST_MSG("expected replenishment wait >= 15 ms, got %lld ms", (long long)elapsed);
    TEST_CHECK(wait_for_tx_packets_and_bytes(&mock, 22, sizeof(pcm)));

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    mock_stop(&mock);
}

TEST_LIST =
{
    { "tx_lead_fragment_deadline", test_tx_lead_fragment_deadline },
#ifdef HAVE_SAMPLERATE
    { "drain_converted_tx_frame", test_drain_converted_tx_frame },
#endif
    { "tx_lead_partial_tail", test_tx_lead_partial_tail },
    { "tx_lead_segment_boundaries", test_tx_lead_segment_boundaries },
    { "tx_lead_retries_transient_stall_within_deadline", test_tx_lead_retries_transient_stall_within_deadline },
    { "tx_lead_unaligned_writes_no_spurious_underruns", test_tx_lead_unaligned_writes_no_spurious_underruns },
    { "tx_lead_mute_unmute_restarts_segment", test_tx_lead_mute_unmute_restarts_segment },
    { "tx_lead_replenishment_pacing", test_tx_lead_replenishment_pacing },
    { "rig_open_close",            test_stream_rig_open_close },
    { "async_conf_is_harmless",    test_stream_async_conf_is_harmless },
    { "async_conf_survives_failed_open", test_stream_async_conf_survives_failed_open },
    { "open_close_each_type",      test_stream_open_close_each_type },
    { "drain_waits_for_partial_tx_frame", test_drain_waits_for_partial_tx_frame },
    { "drain_remembers_failed_tx_frame", test_drain_remembers_failed_tx_frame },
    { "tx_retry_drain", test_tx_retry_drain },
    { "tx_retry_retirement", test_tx_retry_retirement },
    { "tx_retry_reconnect", test_tx_retry_reconnect },
    { "reopen",                    test_stream_reopen },
    { "open_rejects_bad_config",   test_stream_open_rejects_bad_config },
    { "left_open_at_rig_close",    test_stream_left_open_at_rig_close },
    { "iq_mode",                   test_stream_iq_mode },
    { "open_fails_after_alloc",    test_stream_open_fails_after_alloc },
    { "caps_declare_native_only",  test_caps_declare_native_only },
    { "audio_rate_pinned_to_session", test_audio_rate_pinned_to_session },
    { "audio_channels_pinned_to_codec", test_audio_channels_pinned_to_codec },
    { "non_native_request_is_converted", test_non_native_request_is_converted },
    { "linear8_is_widened_to_the_pivot", test_linear8_is_widened_to_the_pivot },
    { "linear8_serves_u8_natively", test_linear8_serves_u8_natively },
    { "iq_needs_the_16bit_stereo_codec", test_iq_needs_the_16bit_stereo_codec },
    { "mulaw_is_served_through_the_pivot", test_mulaw_is_served_through_the_pivot },
    { "rx_audio_gap_concealed",    test_rx_audio_gap_concealed },
    { "rx_iq_gap_marked",          test_rx_iq_gap_marked },
    { "rx_audio_window_recovers_retransmit", test_rx_audio_window_recovers_retransmit },
    { "session_loss_fails_streams", test_session_loss_fails_streams },
    { "rx_reopen_reads_no_stale_audio", test_rx_reopen_reads_no_stale_audio },
    { "rx_joining_tx_reads_no_stale_audio", test_rx_joining_tx_reads_no_stale_audio },
    { "second_rx_stream_refused",  test_second_rx_stream_refused },
    { "rx_audio_restart_unsized",  test_rx_audio_restart_unsized },
    { "rx_anchor_index_under_rate_conversion", test_rx_anchor_index_under_rate_conversion },
    { "require_native_rate_allows_format_conversion", test_require_native_rate_allows_format_conversion },
    { "require_native_rate_refuses_resampling", test_require_native_rate_refuses_resampling },
    { "require_native_channels_refuses_mapping", test_require_native_channels_refuses_mapping },
    { "require_native_all_opens_untouched", test_require_native_all_opens_untouched },
    { "tx_close_discards_replay_history", test_tx_close_discards_replay_history },
    { "tx_overlap_reopen_discards_old_replay_history", test_tx_overlap_reopen_discards_old_replay_history },
    { "tx_terminal_failure_discards_replay_history", test_tx_terminal_failure_discards_replay_history },
    { "tx_close_discards_partial_frame", test_tx_close_discards_partial_frame },
    { "tx_failure_discards_partial_frame", test_tx_failure_discards_partial_frame },
    { "drain_reports_session_loss_when_idle", test_drain_reports_session_loss_when_idle },
    { "drain_reports_session_loss_with_inflight_frame", test_drain_reports_session_loss_with_inflight_frame },
    { "drain_close_takes_precedence_over_session_loss", test_drain_close_takes_precedence_over_session_loss },
    { "drain_wakes_on_mid_wait_session_loss", test_drain_wakes_on_mid_wait_session_loss },
    { "drain_reports_stale_generation_after_reconnect", test_drain_reports_stale_generation_after_reconnect },
    { "tx_encode_failure_fails_stream_and_fences_replay", test_tx_encode_failure_fails_stream_and_fences_replay },
    { "tx_drain_succeeds_despite_audio_socket_receive_error", test_tx_drain_succeeds_despite_audio_socket_receive_error },
    { NULL, NULL }
};
