/*
 *  Hamlib Icom network session tests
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

/* Integration test for the Icom network session against an in-process mock */
/* server over UDP loopback: full handshake + a CI-V command round-trip. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "acutest.h"
#include "network_session.h"
#include "network_seqbuf.h"
#include "network_proto.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>

#include "hamlib/rig.h"

#include "icom_network_mock.h"



void test_session_handshake_and_civ_roundtrip(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int n;

    mock_start(&mock);

    memset(&config, 0, sizeof(config));
    strcpy(config.host, "127.0.0.1");
    config.control_port = mock.ctrl_port;
    strcpy(config.username, "user");
    strcpy(config.password, "pass");
    strcpy(config.client_name, "hamlib");
    strcpy(config.radio_name, "IC-7610");
    config.rx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config.sample_rate = 48000;

    s = icom_network_session_alloc(&config);
    TEST_CHECK(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);

    /* CI-V command -> response round-trip through the session seam */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));

    n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
    TEST_CHECK(n == (int)sizeof(mock_freq_resp));

    if (n == (int)sizeof(mock_freq_resp))
    {
        TEST_CHECK(memcmp(rx, mock_freq_resp, n) == 0);
    }

    icom_network_session_free(s);
    mock_stop(&mock);
    TEST_CHECK(mock.saw_civ_cmd == 1);
}


void test_session_stale_frame_drain(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int n;

    mock_start(&mock);
    mock.stale_nak = 1;   /* flush a stale NAK at CI-V stream-open */

    memset(&config, 0, sizeof(config));
    strcpy(config.host, "127.0.0.1");
    config.control_port = mock.ctrl_port;
    strcpy(config.username, "user");
    strcpy(config.password, "pass");
    strcpy(config.client_name, "hamlib");
    strcpy(config.radio_name, "IC-7610");
    config.rx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config.sample_rate = 48000;

    s = icom_network_session_alloc(&config);
    TEST_CHECK(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);

    /* the stale NAK must never surface as a command response: the first
     * round-trip after connect returns the real answer */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));

    n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
    TEST_CHECK(n == (int)sizeof(mock_freq_resp));
    TEST_MSG("first frame length=%d first bytes=%02x %02x %02x %02x %02x", n,
             n > 0 ? rx[0] : 0, n > 1 ? rx[1] : 0, n > 2 ? rx[2] : 0,
             n > 3 ? rx[3] : 0, n > 4 ? rx[4] : 0);

    if (n == (int)sizeof(mock_freq_resp))
    {
        TEST_CHECK(memcmp(rx, mock_freq_resp, n) == 0);
    }

    icom_network_session_free(s);
    mock_stop(&mock);
}


/* test router: classify spectrum (cmd 0x27) frames as async and store the
 * length of the last one in the atomic_size_t behind ctx */
static int test_async_router(void *ctx, const unsigned char *frame,
                             size_t length)
{
    if (length >= 6 && frame[4] == 0x27)
    {
        atomic_store((atomic_size_t *)ctx, length);
        return 1; /* consumed */
    }

    return 0; /* let the session queue it as a response */
}

/* The scope frame and the command's reply may come in either order: wait up
 * to 1 s for the frame's length, 0 if none came. */
static size_t wait_async_frame(atomic_size_t *length)
{
    int i;

    for (i = 0; i < 100 && atomic_load(length) == 0; i++)
    {
        hl_usleep(10 * 1000);
    }

    return atomic_load(length);
}

void test_session_async_routing(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    atomic_size_t async_length;
    int n;

    atomic_init(&async_length, 0);
    mock_start(&mock);
    mock.send_spectrum = 1; /* emit a spectrum frame before each response */

    memset(&config, 0, sizeof(config));
    strcpy(config.host, "127.0.0.1");
    config.control_port = mock.ctrl_port;
    strcpy(config.username, "user");
    strcpy(config.password, "pass");
    strcpy(config.radio_name, "IC-7610");
    config.rx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config.sample_rate = 48000;

    s = icom_network_session_alloc(&config);
    TEST_CHECK(s != NULL);
    icom_network_session_set_async_cb(s, test_async_router, &async_length);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));

    /* civ_recv must return the command response, NOT the spectrum frame */
    n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
    TEST_CHECK(n == (int)sizeof(mock_freq_resp));

    if (n == (int)sizeof(mock_freq_resp))
    {
        TEST_CHECK(memcmp(rx, mock_freq_resp, n) == 0);
    }

    /* the spectrum frame was routed to the async callback, not queued */
    TEST_CHECK(wait_async_frame(&async_length) > 0);

    icom_network_session_free(s);
    mock_stop(&mock);
}


void test_session_audio_rx(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t rx[2048];
    int n;

    mock_start(&mock);

    memset(&config, 0, sizeof(config));
    strcpy(config.host, "127.0.0.1");
    config.control_port = mock.ctrl_port;
    strcpy(config.username, "user");
    strcpy(config.password, "pass");
    strcpy(config.radio_name, "IC-7610");
    config.rx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config.sample_rate = 48000;

    s = icom_network_session_alloc(&config);
    TEST_CHECK(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);

    /* start audio: the mock emits one audio payload on stream-open */
    TEST_CHECK(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, NULL)
               == RIG_OK);

    n = icom_network_audio_recv(s, icom_network_session_generation(s), rx,
                                sizeof(rx), 1000, NULL);
    TEST_CHECK(n == (int)sizeof(mock_audio));

    if (n == (int)sizeof(mock_audio))
    {
        TEST_CHECK(memcmp(rx, mock_audio, n) == 0);
    }

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}


/* Shared config for the capability tests: name-based selection (the default),
 * 48 kHz, TX path requested. */
static void capability_config(struct icom_network_session_config *config,
                              const struct mock_server *mock,
                              const char *radio_name)
{
    memset(config, 0, sizeof(*config));
    strcpy(config->host, "127.0.0.1");
    config->control_port = mock->ctrl_port;
    strcpy(config->username, "user");
    strcpy(config->password, "pass");
    strcpy(config->client_name, "hamlib");
    strcpy(config->radio_name, radio_name);
    config->radio_index = -1;
    config->rx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config->tx_codec = ICOM_NETWORK_CODEC_LPCM16;
    config->sample_rate = 48000;
    config->tx_enable = 1;
}

static void mock_add_radio(struct mock_server *m, const char *name, uint8_t civ,
                           uint16_t rx_rate, uint16_t tx_rate)
{
    int i = m->radio_count++;

    TEST_ASSERT(i < (int)(sizeof(m->radios) / sizeof(m->radios[0])));
    m->radios[i].name = name;
    m->radios[i].civ = civ;
    m->radios[i].rx_rate = rx_rate;
    m->radios[i].tx_rate = tx_rate;
}

/* The name sent on connect is the one the server reported, not the model name
 * the backend was configured with. */
void test_session_capability_name_is_echoed(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    mock.radios[0].name = "IC-7610  ";   /* server pads the fixed-width field */

    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(mock.saw_connection_info);
    TEST_CHECK(strcmp((const char *)mock.connection_info + 0x40, "IC-7610") == 0);
    TEST_MSG("name sent = '%s'", (const char *)mock.connection_info + 0x40);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* With several radios advertised, the name picks one and its identity block is
 * echoed verbatim. */
void test_session_capability_select_by_name(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    mock_add_radio(&mock, "IC-9700", 0xa2, MOCK_ALL_RATES, MOCK_ALL_RATES);
    mock_add_radio(&mock, "IC-705", 0xa4, MOCK_ALL_RATES, MOCK_ALL_RATES);

    capability_config(&config, &mock, "IC-705");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(mock.saw_connection_info);
    TEST_CHECK(strcmp((const char *)mock.connection_info + 0x40, "IC-705") == 0);
    /* the mock stamps the entry index into the last identity byte */
    TEST_CHECK(mock.connection_info[0x20 + 0x0f] == 2);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* An explicit index overrides name matching. */
void test_session_capability_select_by_index(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    mock_add_radio(&mock, "IC-9700", 0xa2, MOCK_ALL_RATES, MOCK_ALL_RATES);

    capability_config(&config, &mock, "IC-7610");
    config.radio_index = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(mock.saw_connection_info);
    TEST_CHECK(strcmp((const char *)mock.connection_info + 0x40, "IC-9700") == 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* No advertised radio matches: the open fails rather than connecting to some
 * other radio. */
void test_session_capability_no_match(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);

    capability_config(&config, &mock, "IC-9700");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == -RIG_ECONF);
    TEST_CHECK(mock.saw_connection_info == 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

void test_session_capability_index_out_of_range(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);

    capability_config(&config, &mock, "IC-7610");
    config.radio_index = 3;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == -RIG_ECONF);
    TEST_CHECK(mock.saw_connection_info == 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A rate the radio does not advertise fails at open, where the message can name
 * the rates it does support, rather than later in the audio path. */
void test_session_capability_rate_rejected(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    mock.radios[0].rx_rate = ICOM_NETWORK_RATE_8000;
    mock.radios[0].tx_rate = ICOM_NETWORK_RATE_8000;

    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == -RIG_ECONF);
    TEST_CHECK(mock.saw_connection_info == 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);

    /* the same radio at a rate it does advertise connects */
    mock_start(&mock);
    mock.radios[0].rx_rate = ICOM_NETWORK_RATE_8000;
    mock.radios[0].tx_rate = ICOM_NETWORK_RATE_8000;

    capability_config(&config, &mock, "IC-7610");
    config.sample_rate = 8000;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A radio advertising no TX rate (an RX-only model) still connects, but no TX
 * audio path is requested and none can be opened. */
void test_session_capability_tx_suppressed(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    mock.radios[0].tx_rate = 0;

    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(icom_network_session_tx_audio_available(s) == 0);
    TEST_ASSERT(mock.saw_connection_info);
    TEST_CHECK(mock.connection_info[0x70] == 1);   /* rx_enable */
    TEST_CHECK(mock.connection_info[0x71] == 0);   /* tx_enable suppressed */

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);

    /* and a TX-capable radio does reserve the path */
    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(icom_network_session_tx_audio_available(s) == 1);
    TEST_ASSERT(mock.saw_connection_info);
    TEST_CHECK(mock.connection_info[0x71] == 1);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A loss burst wider than the replay window cannot be recovered packet by
 * packet. The tracker signals that, and the session must resynchronise instead
 * of asking for retransmits forever -- for a long time it signalled and nobody
 * listened. */
void test_session_sequence_resync(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    unsigned civ_resyncs = 0, audio_resyncs = 0;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* Establish the baseline: the tracker ignores the very first sequence it
     * sees, so a gap is only detectable from the second packet onwards. */
    TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    TEST_ASSERT(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);

    icom_network_session_resync_counts(s, &civ_resyncs, NULL);
    TEST_CHECK(civ_resyncs == 0);
    TEST_MSG("a clean link must not resync, got %u", civ_resyncs);

    /* jump further than ICOM_NETWORK_MISSING_FLUSH in one step */
    mock.civ_sequence_jump = ICOM_NETWORK_MISSING_FLUSH + 10;

    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);

    icom_network_session_resync_counts(s, &civ_resyncs, &audio_resyncs);
    TEST_CHECK(civ_resyncs == 1);
    TEST_MSG("expected one CI-V resync, got %u", civ_resyncs);
    TEST_CHECK(audio_resyncs == 0);

    /* and the session keeps working afterwards -- the point of resyncing */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Minimal connected session against the mock, for the CI-V tests below. */
static struct icom_network_session *civ_session(struct mock_server *mock)
{
    struct icom_network_session_config config;
    struct icom_network_session *s;

    capability_config(&config, mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    return s;
}

/* A CI-V reply whose packet happens to be as long as a management packet is
 * still delivered: the CI-V socket classifies by structure, not length. */
void test_session_civ_reply_with_management_length(void)
{
    static const int totals[] = { 0x40, 0x50, 0x60, 0x80, 0x90, 0xa8 };
    struct mock_server mock;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x1a, 0x00, 0xfd };
    uint8_t rx[512];
    size_t i;

    mock_start(&mock);
    s = civ_session(&mock);

    for (i = 0; i < sizeof(totals) / sizeof(totals[0]); i++)
    {
        int want = totals[i] - ICOM_NETWORK_CIV_LEN;
        int n;

        mock.civ_reply_length = want;
        TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
        n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
        TEST_CHECK_(n == want, "packet of 0x%x bytes: got %d-byte frame, expected %d",
                    (unsigned)totals[i], n, want);
    }

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Over the network a radio sends a whole scope line as one CI-V frame (27 00,
 * division 01 of 01): 704 bytes of data on a 689-point scope (IC-7610), 711
 * with the frame around them. The backend must get all of it. */
void test_session_async_long_frame(void)
{
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int after_reply;

    for (after_reply = 0; after_reply <= 1; after_reply++)
    {
        struct mock_server mock;
        struct icom_network_session_config config;
        struct icom_network_session *s;
        atomic_size_t async_length;
        uint8_t rx[256];
        size_t length;

        TEST_CASE(after_reply ? "scope line after the reply"
                  : "scope line before the reply");
        atomic_init(&async_length, 0);
        mock_start(&mock);
        mock.send_spectrum = 1;
        mock.spectrum_length = 711;
        mock.spectrum_after_reply = after_reply;

        capability_config(&config, &mock, "IC-7610");
        s = icom_network_session_alloc(&config);
        TEST_ASSERT(s != NULL);
        icom_network_session_set_async_cb(s, test_async_router, &async_length);
        TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

        TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
        TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);

        length = wait_async_frame(&async_length);
        TEST_CHECK_(length == 711,
                    "spectrum frame of %zu bytes reached the backend, 711 sent",
                    length);

        icom_network_session_free(s);
        mock_stop(&mock);
    }
}

/* The radio numbers its CI-V-socket idles in the same sequence as its frames.
 * Tracking only the frames saw a gap for every idle and kept asking the radio
 * to resend idles (and resynced whenever idles outnumbered the window). */
void test_session_civ_idles_not_requested(void)
{
    struct mock_server mock;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    unsigned civ_resyncs = 99;
    int i;

    mock_start(&mock);
    s = civ_session(&mock);

    /* several commands spread over idles, with more idles in between than the
     * resync threshold would allow */
    for (i = 0; i < 4; i++)
    {
        TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
        TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);
        hl_usleep(i == 2 ? (ICOM_NETWORK_MISSING_FLUSH + 20) * 50 * 1000 : 300 * 1000);
    }

    icom_network_session_resync_counts(s, &civ_resyncs, NULL);
    TEST_CHECK_(mock.civ_retransmit_requests == 0,
                "%d retransmit requests on a clean link",
                mock.civ_retransmit_requests);
    TEST_CHECK_(civ_resyncs == 0, "%u resyncs on a clean link", civ_resyncs);

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A reply that arrives twice is delivered once; a repeated ACK or reply would
 * otherwise be taken as the answer to the next command. */
void test_session_civ_duplicate_dropped(void)
{
    struct mock_server mock;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int n;

    mock_start(&mock);
    s = civ_session(&mock);

    mock.civ_duplicate_reply = 1;
    TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000)
               == (int)sizeof(mock_freq_resp));
    n = icom_network_civ_recv(s, rx, sizeof(rx), 300);
    TEST_CHECK_(n == -RIG_ETIMEOUT, "second copy delivered (%d)", n);

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A radio still holding the previous client's CI-V stream first sends one
 * packet of it, numbered past 0, before or just after the stream is opened,
 * and then numbers the new stream from 0. Asked for the numbers below that
 * packet, it sends the previous stream's packets, addressed to the previous
 * client, once the stream is open. The new stream's packets with those
 * numbers, the reply to the first command among them, must not be taken for
 * copies. */
void test_session_civ_reply_after_left_over_packet(void)
{
    struct mock_server mock;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int n, after_open;

    for (after_open = 0; after_open <= 1; after_open++)
    {
        mock_start(&mock);
        mock.civ_left_over = 40;
        mock.civ_left_over_after_open = after_open;
        s = civ_session(&mock);

        TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
        n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
        TEST_CHECK_(n == (int)sizeof(mock_freq_resp),
                    "first reply, left-over packet %s the open: %d",
                    after_open ? "after" : "before", n);

        icom_network_session_free(s);
        mock_stop(&mock);
    }
}

/* A packet addressed to the previous client is not this stream's, even with
 * the number of the reply that follows it: the reply is the frame read. */
void test_session_civ_reply_after_packet_for_previous_client(void)
{
    struct mock_server mock;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int n;

    mock_start(&mock);
    mock.civ_foreign_before_reply = 1;
    s = civ_session(&mock);

    TEST_ASSERT(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    n = icom_network_civ_recv(s, rx, sizeof(rx), 1000);
    TEST_CHECK_(n == (int)sizeof(mock_freq_resp)
                && memcmp(rx, mock_freq_resp, sizeof(mock_freq_resp)) == 0,
                "first frame read: %d bytes", n);

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A socket error the system would pass on as momentary, and one it would not.
 * The session must tell them apart, and the codes differ per platform. */
#ifdef __MINGW32__
#define TEST_TRANSIENT_SOCKET_ERROR WSAEWOULDBLOCK
#define TEST_HARD_SOCKET_ERROR      WSAECONNRESET
#else
#define TEST_TRANSIENT_SOCKET_ERROR EAGAIN
#define TEST_HARD_SOCKET_ERROR      ECONNREFUSED
#endif

/* Wait up to ms for the session to be declared lost; returns the time taken,
 * or -1 if it stayed valid. */
static int wait_lost(struct icom_network_session *s, int ms)
{
    int waited;

    for (waited = 0; waited < ms; waited += 10)
    {
        if (!icom_network_session_is_valid(s)) { return waited; }

        hl_usleep(10 * 1000);
    }

    return -1;
}

/* The radio stops serving the CI-V stream while the control socket carries
 * on exchanging keepalives. Before, any packet on any socket kept the one
 * liveness clock fresh, so the session looked healthy with CI-V dead. */
void test_session_civ_silence_is_link_timeout(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 60000;
    /* Connection setup drains the handshake traffic, leaving no packet that
     * can refresh the injected CI-V age. */
    mock.civ_idle_ms = 0;
    mock.civ_no_ping_reply = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.civ_silent = 1;
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CONTROL, 0);
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CIV,
                                         config.liveness_timeout_ms + 1);
    waited = wait_lost(s, 3000);
    TEST_CHECK_(waited >= 0, "still valid 3 s after CI-V went silent");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_LINK_TIMEOUT,
                "reason %u", icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A radio that has given up the CI-V stream still answers pings on its
 * socket and sends nothing else. The IC-7760 and IC-9700 do that about 110 s
 * after their link drops, to a session that reconnected meanwhile too. */
void test_session_civ_pings_alone_are_link_timeout(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 60000;
    mock.civ_idle_ms = 0;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.civ_pings_only = 1;
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CONTROL, 0);
    /* Leave time for the ping round trip. A ping that wrongly refreshes
     * liveness moves expiry a full 60 seconds away. */
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CIV,
                                         config.liveness_timeout_ms - 5000);

    mock.saw_ping_reply = 0;
    mock.ask_ping = 1;
    for (waited = 0; waited < 300 && !mock.saw_ping_reply; waited++)
    {
        hl_usleep(10000);
    }
    TEST_ASSERT_(mock.saw_ping_reply, "no CI-V ping reply within 3 s");

    waited = wait_lost(s, 7000);
    TEST_CHECK_(waited >= 0, "still valid 7 s after the CI-V stream stopped");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_LINK_TIMEOUT,
                "reason %u", icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

struct retry_script
{
    int errors[3], attempts, waits;
    int64_t now;
    int step;
    uint8_t packet[64];
    size_t length;
    struct mock_server *mock;
    struct icom_network_session *session;
};

static int64_t retry_now(void *ctx)
{
    return ((struct retry_script *)ctx)->now;
}

static int retry_error(void *ctx, const uint8_t *packet, size_t length)
{
    struct retry_script *script = ctx;

    if (script->attempts == 0)
    {
        TEST_ASSERT(length <= sizeof(script->packet));
        memcpy(script->packet, packet, length);
        script->length = length;
    }
    else if (TEST_CHECK(length == script->length))
    {
        TEST_CHECK(memcmp(script->packet, packet, length) == 0);
    }

    int attempt = script->attempts++;
    return attempt < 3 ? script->errors[attempt] : 0;
}

static int wait_for_audio_packets(struct mock_server *mock, int count)
{
    for (int i = 0; i < 3000 && mock->audio_tx_packets < count; i++)
    {
        hl_usleep(1000);
    }

    return mock->audio_tx_packets == count;
}

static void retry_wait(void *ctx)
{
    struct retry_script *script = ctx;
    struct mock_server *mock = script->mock;

    if (mock && !script->waits)
    {
        uint16_t seq = icom_network_get_le16(script->packet +
                                             ICOM_NETWORK_OFF_SEQUENCE);
        int idles = mock->audio_idle_count;
        /* The second request in this datagram proves the pending one was
         * processed before the retry is released. */
        mock->audio_retransmit_sequence = seq;
        mock->audio_retransmit_last = seq - 1;
        mock->ask_audio_retransmit = 1;
        TEST_CHECK(wait_for_audio_packets(mock, 2));
        TEST_CHECK(mock->audio_tx_sequences[1] == seq - 1);
        TEST_CHECK(mock->audio_idle_count == idles);
    }

    script->waits++;
    script->now += script->step;
}

static void test_session_audio_retry(void)
{
#ifdef __MINGW32__
    const int full = WSAENOBUFS;
#else
    const int full = ENOBUFS;
#endif
    const int busy = TEST_TRANSIENT_SOCKET_ERROR;
    const struct
    {
        const char *name;
        int errors[3], step, result, attempts, waits;
    } cases[] =
    {
        { "before deadline", { busy }, 9, 16, 2, 1 },
        { "still busy after readiness", { busy, busy }, 1, 16, 3, 2 },
        { "no buffers", { full }, 1, 16, 2, 1 },
        { "original deadline", { busy, busy }, 5, -RIG_ETIMEOUT, 2, 2 },
        { "late wake", { full }, 11, -RIG_ETIMEOUT, 1, 1 },
        { "hard error", { TEST_HARD_SOCKET_ERROR }, 1, -RIG_EIO, 1, 0 },
#ifdef __MINGW32__
        { "interrupted", { WSAEINTR }, 1, -RIG_EIO, 1, 0 },
#else
        { "interrupted", { EINTR }, 1, 16, 2, 0 },
#endif
    };
    struct mock_server mock;
    struct icom_network_session_config config;
    unsigned generation;
    uint8_t audio[16] = { 0x46 };

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    struct icom_network_session *s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX, &generation)
                == RIG_OK);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        TEST_CASE(cases[i].name);
        struct retry_script script = { .step = cases[i].step };
        struct icom_network_tx_test_io io = { &script, retry_now, retry_error, retry_wait };
        memcpy(script.errors, cases[i].errors, sizeof(script.errors));
        icom_network_session_test_tx_io(s, &io);
        TEST_CHECK(icom_network_audio_send(s, generation, audio, sizeof(audio))
                   == cases[i].result);
        TEST_CHECK(script.attempts == cases[i].attempts);
        TEST_CHECK(script.waits == cases[i].waits);
        TEST_CHECK(icom_network_get_le16(script.packet + ICOM_NETWORK_OFF_SEQUENCE) == i
                   + 1);
        TEST_CHECK(icom_network_get_be16(script.packet +
                                         ICOM_NETWORK_AUDIO_OFF_SEND_SEQ) == i);
    }

    icom_network_session_test_tx_io(s, NULL);
    icom_network_session_free(s);
    mock_stop(&mock);
}

static void disconnect_during_retry(void *ctx)
{
    struct retry_script *script = ctx;
    script->waits++;
    icom_network_session_disconnect(script->session);
}

static void test_session_audio_retry_disconnect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    unsigned generation;
    uint8_t audio[16] = { 0x22 };
    struct retry_script script = { .errors = { TEST_TRANSIENT_SOCKET_ERROR } };
    struct icom_network_tx_test_io io = { &script, retry_now, retry_error,
        disconnect_during_retry
    };

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    struct icom_network_session *s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX, &generation)
                == RIG_OK);
    script.session = s;
    icom_network_session_test_tx_io(s, &io);
    TEST_CHECK(icom_network_audio_send(s, generation, audio, sizeof(audio))
               == -RIG_EIO);
    TEST_CHECK(script.waits == 1);
    TEST_CHECK(script.attempts == 1);
    TEST_CHECK(!icom_network_session_is_valid(s));
    icom_network_session_free(s);
    mock_stop(&mock);
    TEST_CHECK(mock.audio_tx_packets == 0);
}

static void test_session_audio_retry_replay(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    unsigned generation;
    uint8_t audio[16] = { 0x22 };
    struct retry_script script = { .errors = { TEST_TRANSIENT_SOCKET_ERROR },
               .mock = &mock, .step = 1
    };
    struct icom_network_tx_test_io io = { &script, retry_now, retry_error, retry_wait };

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    struct icom_network_session *s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX, &generation)
                == RIG_OK);
    TEST_ASSERT(icom_network_audio_send(s, generation, audio, sizeof(audio)) == 16);
    TEST_ASSERT(wait_for_audio_packets(&mock, 1));
    icom_network_session_test_tx_io(s, &io);
    audio[0]++;
    TEST_CHECK(icom_network_audio_send(s, generation, audio, sizeof(audio)) == 16);
    TEST_CHECK(script.attempts == 2);
    TEST_ASSERT(wait_for_audio_packets(&mock, 3));

    /* The expired packet leaves a hole between two replayable packets. */
    struct retry_script expired = { .errors = { TEST_TRANSIENT_SOCKET_ERROR },
               .step = 10
    };
    io.ctx = &expired;
    icom_network_session_test_tx_io(s, &io);
    TEST_CHECK(icom_network_audio_send(s, generation, audio, sizeof(audio))
               == -RIG_ETIMEOUT);
    icom_network_session_test_tx_io(s, NULL);
    audio[0]++;
    TEST_CHECK(icom_network_audio_send(s, generation, audio, sizeof(audio)) == 16);
    TEST_ASSERT(wait_for_audio_packets(&mock, 4));
    int idles = mock.audio_idle_count;
    mock.audio_retransmit_sequence = 2;
    mock.audio_retransmit_last = 4;
    mock.ask_audio_retransmit = 1;
    TEST_ASSERT(wait_for_audio_packets(&mock, 6));

    for (int i = 0; i < 3000 && mock.audio_idle_count == idles; i++)
    {
        hl_usleep(1000);
    }

    TEST_CHECK(mock.audio_idle_count == idles + 1);
    TEST_CHECK(mock.audio_idle_sequence == 3);

    for (int i = 2; i <= 4; i += 2)
    {
        TEST_CHECK(mock.tx_datagram_length[i] == script.length);
        TEST_CHECK(memcmp(mock.tx_datagram[i], script.packet, script.length) == 0);
    }

    TEST_CHECK(mock.audio_tx_sequences[5] == 4);
    icom_network_session_free(s);
    mock_stop(&mock);
}

#ifndef __MINGW32__
static void test_session_high_audio_descriptor(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s = NULL;
    int fillers[FD_SETSIZE + 4];
    int count = 0;
    unsigned generation;
    uint8_t audio[16] = { 0x31 };

    /* The mock uses select(). Only raise the client's descriptors. */
    mock_start(&mock);

    while (count < FD_SETSIZE + 4)
    {
        int fd = dup(mock.ctrl_fd);

        if (fd < 0)
        {
            if (errno == EMFILE)
            {
                fprintf(stderr, "Skipping high audio descriptor test: descriptor limit\n");
            }
            else
            {
                TEST_CHECK_(0, "dup failed: %s", strerror(errno));
            }

            goto cleanup;
        }

        fillers[count++] = fd;
    }

    /* Leave room for the three session sockets above FD_SETSIZE. */
    for (int i = 0; i < 3; i++) { close(fillers[--count]); }

    TEST_CHECK(fillers[count - 1] >= FD_SETSIZE);
    capability_config(&config, &mock, "IC-7610");
    config.tx_enable = 1;
    s = icom_network_session_alloc(&config);

    if (TEST_CHECK(s != NULL)
            && TEST_CHECK(icom_network_session_connect(s) == RIG_OK)
            && TEST_CHECK(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX,
                          &generation) == RIG_OK))
    {
        struct retry_script script = { .errors = { EAGAIN } };
        struct icom_network_tx_test_io io = { &script, retry_now, retry_error, NULL };
        icom_network_session_test_tx_io(s, &io);
        TEST_CHECK(icom_network_audio_send(s, generation, audio,
                                           sizeof(audio)) == (int)sizeof(audio));
        TEST_CHECK(script.attempts == 2);
        TEST_CHECK(wait_for_audio_packets(&mock, 1));
        icom_network_session_test_tx_io(s, NULL);
        icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_TX, generation);
    }

cleanup:
    icom_network_session_free(s);

    while (count) { close(fillers[--count]); }

    mock_stop(&mock);
}

static void test_session_civ_send_after_shutdown(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    const uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    struct sigaction action = { 0 }, previous, observed;
    int fd;

    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    TEST_ASSERT(sigaction(SIGPIPE, &action, &previous) == 0);
    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);

    if (!TEST_CHECK(s != NULL)
            || !TEST_CHECK(icom_network_session_connect(s) == RIG_OK))
    {
        goto cleanup;
    }

    /* The session owns its descriptors. Identify the client socket by the
     * mock's unique loopback endpoint to induce EPIPE on the real send. */
    for (fd = 0; fd < FD_SETSIZE; ++fd)
    {
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);

        if (getpeername(fd, (struct sockaddr *)&peer, &length) == 0
                && peer.sin_family == AF_INET
                && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK)
                && peer.sin_port == htons(mock.civ_port))
        {
            break;
        }
    }

    if (TEST_CHECK(fd < FD_SETSIZE) && TEST_CHECK(shutdown(fd, SHUT_WR) == 0))
    {
        TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == -RIG_EIO);
    }

cleanup:
    icom_network_session_free(s);
    mock_stop(&mock);

    if (TEST_CHECK(sigaction(SIGPIPE, &previous, &observed) == 0))
    {
        TEST_CHECK(observed.sa_handler == SIG_DFL);
    }
}
#endif

/* The radio's CI-V port refuses packets. Where the system reports that (an
 * ICMP port-unreachable reaching a connected UDP socket), it shows up as a
 * socket error on the send or the receive, a CI-V command fails at once
 * instead of timing out, and the session is lost as SOCKET_ERROR rather than
 * LINK_TIMEOUT once the liveness timeout runs out. Windows does not report it
 * on a loopback socket, so there the refusal is indistinguishable from
 * silence and only the loss itself is checked. */
void test_session_civ_port_refusing_is_socket_error(void)
{
#ifdef __MINGW32__
    /* Windows does not report a refused local port to a connected UDP socket,
     * so there is nothing to observe here; the injected-error test below
     * covers the same paths on every system. */
    TEST_MSG("skipped: Windows does not report a refused loopback port");
    TEST_CHECK(1);
    return;
#else
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int i, eio = 0, waited = -1;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.close_civ = 1;

    for (i = 0; i < 40; i++)
    {
        if (icom_network_civ_send(s, cmd, sizeof(cmd)) == -RIG_EIO) { eio++; }

        if (!icom_network_session_is_valid(s))
        {
            waited = i * 100;
            break;
        }

        hl_usleep(100 * 1000);
    }

    /* No lower bound on the time: the timeout is measured from the socket's
     * last packet, which is already a little way in the past when the port
     * closes. */
    TEST_CHECK_(waited >= 0 && waited < 3000, "lost after %d ms", waited);
    TEST_CHECK_(eio > 0, "no CI-V send reported the refused port");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_SOCKET_ERROR,
                "reason %u", icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
#endif
}

/* The same paths driven through the test seam, so they are covered where the
 * system will not produce a real socket error (Windows, for a local peer):
 * a socket that reported an error fails its sends at once, and silence after
 * it is reported as SOCKET_ERROR rather than LINK_TIMEOUT. */
void test_session_injected_socket_error_is_socket_error(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    /* Nothing may arrive on the CI-V stream once the error is injected: any
     * packet clears it (see icom_network_session_rx_common), and silencing
     * the mock cannot recall one already on its way. Idles off, and no answer
     * to the ping the client sends the moment its CI-V thread starts --
     * connect() drains what the handshake produced, so the stream is then
     * provably quiet. */
    mock.civ_idle_ms = 0;
    mock.civ_no_ping_reply = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* The socket has to stay silent, or the next packet clears the error. */
    mock.civ_silent = 1;
    icom_network_session_test_fail_socket(s, ICOM_NETWORK_ROLE_CIV,
                                          TEST_HARD_SOCKET_ERROR);

    TEST_CHECK_(icom_network_civ_send(s, cmd, sizeof(cmd)) == -RIG_EIO,
                "a send on a failing socket must not report success");

    waited = wait_lost(s, 3000);
    TEST_CHECK_(waited >= 0, "still valid 3 s after the error");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_SOCKET_ERROR,
                "reason %u, expected SOCKET_ERROR",
                icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Sockets usually go quiet together, and then the reason should be the more
 * telling one: only the CI-V socket here reports an error, and the control
 * socket -- silent, healthy, and the first one checked -- must not turn that
 * into plain silence. Both are put well past the timeout, CI-V the fresher of
 * the two so it is reached last, which is the case that used to be masked. */
void test_session_socket_error_wins_over_a_silent_link(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    /* The CI-V stream must be provably quiet before the error goes in: an
     * idle, or an answer to the ping the client sends when its CI-V thread
     * starts, would clear it again and refresh that socket past the control
     * one. */
    mock.civ_idle_ms = 0;
    mock.civ_no_ping_reply = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* Nothing answers from here on, so the ages set below stand. */
    mock.go_silent = 1;
    icom_network_session_test_fail_socket(s, ICOM_NETWORK_ROLE_CIV,
                                          TEST_HARD_SOCKET_ERROR);
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CONTROL, 5000);
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_CIV, 4900);

    waited = wait_lost(s, 3000);
    TEST_CHECK_(waited >= 0, "still valid 3 s after the link went quiet");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_SOCKET_ERROR,
                "reason %u, expected SOCKET_ERROR",
                icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}


/* A momentary error is not a failing socket: the send still goes out, and if
 * the radio then goes quiet the session is lost as plain silence. This is what
 * keeps a busy send buffer or an interrupted call from being read as a dead
 * link -- and the codes that mean "momentary" are platform-specific, so this
 * covers the Windows list where it runs. */
void test_session_transient_socket_error_is_not_a_failure(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    /* Nothing may arrive on the CI-V stream once the error is injected: any
     * packet clears it (see icom_network_session_rx_common), and silencing
     * the mock cannot recall one already on its way. Idles off, and no answer
     * to the ping the client sends the moment its CI-V thread starts --
     * connect() drains what the handshake produced, so the stream is then
     * provably quiet. */
    mock.civ_idle_ms = 0;
    mock.civ_no_ping_reply = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.civ_silent = 1;
    icom_network_session_test_fail_socket(s, ICOM_NETWORK_ROLE_CIV,
                                          TEST_TRANSIENT_SOCKET_ERROR);

    TEST_CHECK_(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd),
                "a momentary error must not fail the send");

    waited = wait_lost(s, 3000);
    TEST_CHECK_(waited >= 0, "still valid 3 s after the radio went quiet");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_LINK_TIMEOUT,
                "reason %u, expected LINK_TIMEOUT",
                icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* With the liveness timeout at 0 (never give up), socket errors do not end the
 * session either; where the system reports a refused port, commands also fail
 * at once while it lasts (see above for Windows). */
void test_session_socket_errors_respect_liveness_disabled(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int i, eio = 0;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 0;
    /* Nothing may arrive on the CI-V stream once the error is injected: any
     * packet clears it (see icom_network_session_rx_common), and silencing
     * the mock cannot recall one already on its way. Idles off, and no answer
     * to the ping the client sends the moment its CI-V thread starts --
     * connect() drains what the handshake produced, so the stream is then
     * provably quiet. */
    mock.civ_idle_ms = 0;
    mock.civ_no_ping_reply = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* through the seam, so this holds on systems that never report a refused
     * port of their own */
    mock.civ_silent = 1;
    icom_network_session_test_fail_socket(s, ICOM_NETWORK_ROLE_CIV,
                                          TEST_HARD_SOCKET_ERROR);

    for (i = 0; i < 25; i++)
    {
        if (icom_network_civ_send(s, cmd, sizeof(cmd)) == -RIG_EIO) { eio++; }

        hl_usleep(100 * 1000);
    }

    TEST_CHECK_(eio > 0, "a send on a failing socket must not report success");
    TEST_CHECK_(icom_network_session_is_valid(s),
                "session lost (reason %u) with the liveness timeout disabled",
                icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Freeing a session whose reconnect thread is running, without a disconnect
 * first: the thread has cleared connected, so free() used to skip the join and
 * free the session under it. Both the handshake phase (the radio still
 * silent) and the backoff phase (every attempt refused at once) are covered;
 * free() must return promptly and nothing may be sent afterwards. */
static void free_during_reconnect(int refuse)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    struct timespec t0, t1;
    long elapsed_ms;
    int before;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 500;
    config.auto_reconnect = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.go_silent = 1;
    TEST_ASSERT(wait_lost(s, 3000) >= 0);

    if (refuse)
    {
        /* answer again, but refuse the connection: attempts fail quickly and
         * the thread spends its time in backoff */
        mock.status_error = 1;
        mock.go_silent = 0;
        hl_usleep(2500 * 1000);
    }
    else
    {
        /* first attempt after 1 s of backoff, then a long handshake */
        hl_usleep(1600 * 1000);
    }

    clock_gettime(CLOCK_MONOTONIC, &t0);
    icom_network_session_free(s);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000
                 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

    TEST_CHECK_(elapsed_ms < 1500, "free() took %ld ms", elapsed_ms);

    /* Let anything already on its way arrive before counting: what this looks
     * for is a thread that outlived free() and keeps sending, which shows up
     * as traffic for as long as it runs. */
    hl_usleep(300 * 1000);
    before = mock.rx_packets;
    hl_usleep(2500 * 1000);
    TEST_CHECK_(mock.rx_packets == before,
                "%d packets sent after free()", mock.rx_packets - before);

    mock_stop(&mock);
}

void test_session_free_during_reconnect_handshake(void)
{
    free_during_reconnect(0);
}

void test_session_free_during_reconnect_backoff(void)
{
    free_during_reconnect(1);
}

#ifdef __MINGW32__
/* An application that links libhamlib and opens an Icom LAN rig has not
 * started Winsock, and the session opens its sockets itself rather than
 * through network_open(), so it has to hold a reference of its own.
 *
 * Winsock counts references, so the check is: with only the session holding
 * one, sockets still work; once it is freed, they do not. The process is put
 * into a known state first -- every reference released -- because this test
 * cannot otherwise tell its own reference from someone else's, and a test
 * that cannot fail is worse than no test. Nothing else in this process is
 * using sockets at that point: each test starts and stops its own mock. */
void test_session_starts_winsock(void)
{
    struct icom_network_session_config config;
    struct icom_network_session *s;
    WSADATA wsadata;
    SOCKET probe;

    while (WSACleanup() == 0) { }   /* drain every reference */

    probe = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT_(probe == INVALID_SOCKET,
                 "Winsock is still started after releasing every reference");

    /* one of our own, so the rest of the process keeps working */
    TEST_ASSERT(WSAStartup(MAKEWORD(2, 2), &wsadata) == 0);

    memset(&config, 0, sizeof(config));
    strcpy(config.host, "127.0.0.1");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    /* drop ours: the session's reference alone must keep Winsock up */
    WSACleanup();
    probe = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_CHECK_(probe != INVALID_SOCKET,
                "the session holds no Winsock reference (error %d)",
                WSAGetLastError());

    if (probe != INVALID_SOCKET) { closesocket(probe); }

    /* and it gives that reference back */
    icom_network_session_free(s);
    probe = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_CHECK_(probe == INVALID_SOCKET,
                "the session did not release its Winsock reference");

    if (probe != INVALID_SOCKET) { closesocket(probe); }

    /* leave the process as the tests after this one expect to find it */
    WSAStartup(MAKEWORD(2, 2), &wsadata);
}
#endif

/* Application calls racing a reconnect that replaces the sockets: they must
 * fail cleanly (not send on a closed or reused descriptor), and work again
 * once the session is back. Meant to be run under ThreadSanitizer too. */
struct hammer
{
    struct icom_network_session *s;
    HAMLIB_ATOMIC int stop;
    HAMLIB_ATOMIC int sent, failed;
};

static void *hammer_civ(void *arg)
{
    struct hammer *h = arg;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };

    while (!h->stop)
    {
        if (icom_network_civ_send(h->s, cmd, sizeof(cmd)) > 0) { h->sent++; }
        else { h->failed++; }

        hl_usleep(2 * 1000);
    }

    return NULL;
}

void test_session_civ_send_during_reconnect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct hammer h;
    pthread_t thread;
    int cycle;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 300;
    config.auto_reconnect = 1;
    memset(&h, 0, sizeof(h));
    h.s = icom_network_session_alloc(&config);
    TEST_ASSERT(h.s != NULL);
    TEST_ASSERT(icom_network_session_connect(h.s) == RIG_OK);
    TEST_ASSERT(pthread_create(&thread, NULL, hammer_civ, &h) == 0);

    for (cycle = 0; cycle < 2; cycle++)
    {
        int waited;

        mock.go_silent = 1;
        TEST_CHECK(wait_lost(h.s, 3000) >= 0);
        mock.go_silent = 0;

        for (waited = 0; waited < 8000 && !icom_network_session_is_valid(h.s);
                waited += 10)
        {
            hl_usleep(10 * 1000);
        }

        TEST_CHECK_(icom_network_session_is_valid(h.s),
                    "cycle %d: not re-established", cycle);
    }

    h.sent = 0;
    hl_usleep(300 * 1000);
    TEST_CHECK_(h.sent > 0, "no CI-V send succeeded after the reconnects");

    h.stop = 1;
    pthread_join(thread, NULL);
    icom_network_session_free(h.s);
    mock_stop(&mock);
}

/* A lost handshake reply is recovered the way the protocol intends: the gap
 * the radio's next tracked packet leaves is noticed and the reply requested
 * again. Resending the request does not help, because the radio has already
 * received that sequence and does not answer it twice. */
void test_session_handshake_recovers_lost_reply(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    struct timespec t0, t1;
    long elapsed_ms;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    mock.ctrl_tracked = 1;
    mock.ctrl_ignore_resends = 1;
    mock.drop_capabilities_replies = 1;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000
                 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

    TEST_CHECK_(mock.ctrl_retransmit_requests >= 1,
                "the lost capabilities reply must be requested again");
    TEST_CHECK_(elapsed_ms < 3000, "connect took %ld ms", elapsed_ms);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio numbers its tracked replies from 0, so the login response is the
 * very first one. Lost, it leaves no gap to notice unless tracking expects 0;
 * found on an IC-7610 with 5% loss, where a lost capabilities reply (1) right
 * after the login response (0) failed the connect. */
void test_session_handshake_recovers_lost_first_reply(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    mock.ctrl_tracked = 1;
    mock.ctrl_ignore_resends = 1;
    mock.drop_login_replies = 1;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK_(mock.ctrl_retransmit_requests >= 1,
                "the lost login reply must be requested again");

    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A connect that fails after login gives the token back and disconnects, so
 * the radio does not hold the slot and refuse the next attempt. */
void test_session_failed_connect_releases_slot(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    mock.status_error = 0xffffffffu;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == -RIG_EPROTO);

    for (waited = 0; waited < 100 && (mock.saw_token_remove == 0
                                      || mock.saw_ctrl_disconnect == 0); waited++)
    {
        usleep(10 * 1000);
    }

    TEST_CHECK_(mock.saw_token_remove >= 1,
                "the token must be removed after a failed connect");
    TEST_CHECK_(mock.saw_ctrl_disconnect >= 1,
                "the control socket must disconnect after a failed connect");
    icom_network_session_free(s);

    /* And a new attempt then succeeds. */
    mock.status_error = 0;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}


static void check_login_rejection(uint32_t error, int expected)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    mock.login_error = error;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == expected);

    for (waited = 0; waited < 100 && !mock.saw_ctrl_disconnect; waited++)
    {
        usleep(10 * 1000);
    }

    TEST_CHECK(mock.saw_ctrl_disconnect >= 1);
    TEST_CHECK(mock.saw_connection_info == 0);
    TEST_CHECK(mock.saw_token_remove == 0);
    icom_network_session_free(s);

    mock.login_error = 0;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(mock.saw_connection_info >= 1);
    icom_network_session_free(s);
    mock_stop(&mock);
}

void test_session_login_credentials_rejected(void)
{
    check_login_rejection(0xfeffffffu, -RIG_ESECURITY);
}

void test_session_login_unknown_rejection(void)
{
    check_login_rejection(0xffffffffu, -RIG_ERJCTED);
    check_login_rejection(0xfffffffeu, -RIG_ERJCTED); /* wire fe ff ff ff */
}

/* ---- audio ordering and loss (reorder window) ---- */

struct audio_rx_item
{
    int seq;                          /* the payload's first sample value */
    int bytes;
    struct icom_network_audio_loss loss;
};

/* Start audio with the given reorder window and swallow the one packet the mock
 * emits on stream-open (sequence 0), so scripts start from a clean baseline. */
static struct icom_network_session *audio_session(struct mock_server *mock,
        uint32_t reorder_ms)
{
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t rx[2048];

    capability_config(&config, mock, "IC-7610");
    config.rx_reorder_ms = reorder_ms;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, NULL)
                == RIG_OK);
    TEST_ASSERT(icom_network_audio_recv(s, icom_network_session_generation(s),
                                        rx, sizeof(rx), 1000, NULL) > 0);

    return s;
}

static void audio_script(struct mock_server *mock, const uint16_t *seqs,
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

/* Collect up to max payloads, stopping after idle_ms with nothing new. */
static int audio_collect(struct icom_network_session *s,
                         struct audio_rx_item *items, int max, int idle_ms)
{
    uint8_t rx[2048];
    int count = 0;

    while (count < max)
    {
        struct icom_network_audio_loss loss;
        int n = icom_network_audio_recv(s, icom_network_session_generation(s),
                                        rx, sizeof(rx), idle_ms, &loss);

        if (n <= 0) { break; }

        items[count].seq = rx[0] | (rx[1] << 8);
        items[count].bytes = n;
        items[count].loss = loss;
        count++;
    }

    return count;
}

/* Window 0: a gap is attached to the payload after it, sized from the packet
 * sizes already seen, and no retransmit is ever asked for. */
void test_session_audio_window0_gap(void)
{
    static const uint16_t script[] = { 1, 2, 5, 6 };
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    int n;

    mock_start(&mock);
    s = audio_session(&mock, 0);

    audio_script(&mock, script, 4);
    n = audio_collect(s, got, 8, 500);

    TEST_CHECK_(n == 4, "got %d payloads, expected 4", n);

    if (n == 4)
    {
        TEST_CHECK(got[0].seq == 1 && got[1].seq == 2);
        TEST_CHECK(got[2].seq == 5 && got[3].seq == 6);
        TEST_CHECK(got[0].loss.lost_packets == 0 && got[1].loss.lost_packets == 0);
        TEST_CHECK_(got[2].loss.lost_packets == 2, "lost_packets=%u",
                    got[2].loss.lost_packets);
        TEST_CHECK_(got[2].loss.lost_bytes == 32, "lost_bytes=%u (2 x 16)",
                    got[2].loss.lost_bytes);
        TEST_CHECK(got[3].loss.lost_packets == 0);
    }

    usleep(300 * 1000);
    TEST_CHECK_(mock.audio_retransmit_requests == 0,
                "window 0 must not request retransmits, saw %d",
                mock.audio_retransmit_requests);

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Window 0: a packet that arrives after the one following it is dropped, never
 * played out of order. */
void test_session_audio_window0_late_dropped(void)
{
    static const uint16_t script[] = { 1, 3, 2, 4 };
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    struct stream_reorder_stats st;
    int n;

    mock_start(&mock);
    s = audio_session(&mock, 0);

    audio_script(&mock, script, 4);
    n = audio_collect(s, got, 8, 500);

    TEST_CHECK_(n == 3, "got %d payloads, expected 3", n);

    if (n == 3)
    {
        TEST_CHECK(got[0].seq == 1 && got[1].seq == 3 && got[2].seq == 4);
        TEST_CHECK(got[1].loss.lost_packets == 1);
    }

    icom_network_session_audio_stats(s, &st);
    TEST_CHECK_(st.late == 1, "late=%llu", (unsigned long long)st.late);

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A window puts a reordered packet back in place, with no loss reported. */
void test_session_audio_window_reorders(void)
{
    static const uint16_t script[] = { 1, 3, 2, 4 };
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    int n, i;

    mock_start(&mock);
    s = audio_session(&mock, 200);

    audio_script(&mock, script, 4);
    n = audio_collect(s, got, 8, 600);

    TEST_CHECK_(n == 4, "got %d payloads, expected 4", n);

    for (i = 0; i < n; i++)
    {
        TEST_CHECK_(got[i].seq == i + 1, "payload %d is seq %d", i, got[i].seq);
        TEST_CHECK(got[i].loss.lost_packets == 0 && !got[i].loss.lost_unsized);
    }

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A window asks the radio for a missing packet and slots the resend into place:
 * nothing is lost. */
void test_session_audio_window_retransmit_recovers(void)
{
    static const uint16_t script[] = { 1, 2, 4, 5 };
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    int n, i;

    mock_start(&mock);
    s = audio_session(&mock, 300);

    mock.audio_withheld = 3;
    mock.audio_withheld_bytes = 16;
    audio_script(&mock, script, 4);
    n = audio_collect(s, got, 8, 800);

    TEST_CHECK_(n == 5, "got %d payloads, expected 5", n);

    for (i = 0; i < n; i++)
    {
        TEST_CHECK_(got[i].seq == i + 1, "payload %d is seq %d", i, got[i].seq);
        TEST_CHECK(got[i].loss.lost_packets == 0);
    }

    TEST_CHECK(mock.audio_retransmit_requests >= 1);
    TEST_CHECK(mock.audio_withheld == -1);

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The hold window used by the retransmission tests. The session repeats a
 * request every window/2, capped at 100 ms, so the second request falls due
 * 100 ms after the hole and the window does not close for another 300 ms.
 * Nothing here turns on the machine being able to hold a deadline: the test
 * waits for the session to repeat the request, not for time to pass. The
 * window/2 spacing itself is checked, against a fake clock, by
 * test_stream_reorder's next_request test. */
#define AUDIO_RETRY_WINDOW_MS 400

/* Wait until the mock has seen `want` retransmit requests on the audio
 * socket. Returns the count it reached, so a caller that timed out can say
 * how far it got. */
static int audio_wait_requests(struct mock_server *mock, int want,
                               int timeout_ms)
{
    int waited;

    for (waited = 0; waited < timeout_ms; waited += 5)
    {
        int seen = mock->audio_retransmit_requests;

        if (seen >= want) { return seen; }

        hl_usleep(5 * 1000);
    }

    return mock->audio_retransmit_requests;
}

/* Packet 3 is withheld and the first resend is dropped, so the packet only
 * arrives if the session asks a second time. `trailing` says whether traffic
 * keeps flowing after the hole: without it the receiver has nothing to wake
 * it but the retry deadline itself. */
static void audio_retry_check(int trailing)
{
    static const uint16_t with_trailing[] = { 1, 2, 4, 5 };
    static const uint16_t without_trailing[] = { 1, 2, 4 };
    const uint16_t *script = trailing ? with_trailing : without_trailing;
    int count = trailing ? 4 : 3;
    int expected = count + 1;          /* the withheld packet, recovered */
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    int n, i, requests;

    mock_start(&mock);
    s = audio_session(&mock, AUDIO_RETRY_WINDOW_MS);

    mock.audio_withheld = 3;
    mock.audio_withheld_bytes = 16;
    mock.audio_withheld_ignore = 1;   /* the first resend is lost */
    audio_script(&mock, script, count);

    requests = audio_wait_requests(&mock, 2, 3000);
    TEST_CHECK_(requests >= 2, "the lost resend was requested %d time(s)",
                requests);

    n = audio_collect(s, got, 8, 600);
    TEST_CHECK_(n == expected, "got %d packets, expected %d", n, expected);

    for (i = 0; i < n; i++)
    {
        TEST_CHECK_(got[i].seq == i + 1, "packet %d has sequence %u", i,
                    got[i].seq);
        TEST_CHECK_(got[i].loss.lost_packets == 0,
                    "packet %d reported %u lost", i, got[i].loss.lost_packets);
    }

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* How long the receive loop is allowed to sleep, against a clock the test
 * supplies -- the one part of the retransmit path whose timing can be pinned
 * down exactly, since it is a pure function of the reorder state.
 *
 * The 400 ms window the tests above use leaves the retry inside the loop's
 * 50 ms idle poll, so the poll alone would carry it. A short window does not:
 * there the wait has to shorten to the retry, or the loop sleeps past it and
 * the packet is given up when the window closes. That is the case hardware
 * loss run 3 found, and the case checked here. */
void test_session_audio_wait_follows_the_retry(void)
{
    struct stream_reorder *r = stream_reorder_new(60, 16, 64, 50, 16);
    const uint8_t payload[1] = { 0 };
    struct stream_reorder_item item;
    uint32_t missing[4];
    static const int64_t period = 30;   /* half of the 60 ms window */

    TEST_ASSERT(r != NULL);

    /* Nothing held: the loop sleeps its full poll interval. */
    TEST_CHECK_(icom_network_session_audio_wait_ms(r, 0, period) == 50,
                "idle wait was %d ms",
                icom_network_session_audio_wait_ms(r, 0, period));

    stream_reorder_push(r, 1, payload, sizeof(payload), 0);
    stream_reorder_push(r, 3, payload, sizeof(payload), 0);

    /* Release what is ready, the way the receive loop does, leaving only the
     * hole at 2 and the packet held behind it. */
    while (stream_reorder_pop(r, 0, &item) == STREAM_REORDER_PACKET) { }

    /* Sequence 2 is missing and has never been asked for: no sleeping. */
    TEST_CHECK_(icom_network_session_audio_wait_ms(r, 0, period) == 0,
                "wait before the first request was %d ms",
                icom_network_session_audio_wait_ms(r, 0, period));

    TEST_CHECK(stream_reorder_missing(r, 0, period, missing, 4) == 1);

    /* Asked for at 0, so the repeat falls due at 30 -- inside the poll
     * interval, and only sent on time if the wait follows it. */
    TEST_CHECK_(icom_network_session_audio_wait_ms(r, 0, period) == 30,
                "wait to the repeat was %d ms",
                icom_network_session_audio_wait_ms(r, 0, period));
    TEST_CHECK_(icom_network_session_audio_wait_ms(r, 20, period) == 10,
                "wait to the repeat at t=20 was %d ms",
                icom_network_session_audio_wait_ms(r, 20, period));

    /* Past the window nothing can be asked for again, and the packet is
     * released now, so the loop must not sleep on it. */
    TEST_CHECK_(icom_network_session_audio_wait_ms(r, 60, period) == 0,
                "wait at the deadline was %d ms",
                icom_network_session_audio_wait_ms(r, 60, period));

    stream_reorder_free(r);
}


/* A resend that is itself lost is asked for again, and the packet comes back
 * in order. Traffic keeps flowing after the hole here. */
void test_session_audio_retry_after_lost_resend(void)
{
    audio_retry_check(1);
}

/* The same with nothing arriving after the hole, so the repeat has to be
 * issued by the receive loop on its own rather than off an incoming packet. */
void test_session_audio_retry_without_traffic(void)
{
    audio_retry_check(0);
}


/* A window gives up on a packet that never comes, after the window, and
 * reports it once. */
void test_session_audio_window_gives_up(void)
{
    static const uint16_t script[] = { 1, 2, 4, 5 };
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[8];
    int n;

    mock_start(&mock);
    s = audio_session(&mock, 100);

    audio_script(&mock, script, 4);
    n = audio_collect(s, got, 8, 600);

    TEST_CHECK_(n == 4, "got %d payloads, expected 4", n);

    if (n == 4)
    {
        TEST_CHECK(got[2].seq == 4);
        TEST_CHECK_(got[2].loss.lost_packets == 1, "lost_packets=%u",
                    got[2].loss.lost_packets);
        TEST_CHECK(got[3].loss.lost_packets == 0);
    }

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A reader that falls behind loses the oldest payloads, and the loss is carried
 * to the first payload it does get, exactly in bytes. */
void test_session_audio_queue_overflow_reported(void)
{
    struct mock_server mock;
    struct icom_network_session *s;
    struct audio_rx_item got[128];
    uint16_t script[100];
    uint32_t overrun = 0;
    int n, i;

    mock_start(&mock);
    s = audio_session(&mock, 0);

    for (i = 0; i < 100; i++) { script[i] = (uint16_t)(i + 1); }

    audio_script(&mock, script, 100);
    usleep(500 * 1000);                 /* do not read while they arrive */
    n = audio_collect(s, got, 128, 300);

    for (i = 0; i < n; i++) { overrun += got[i].loss.overrun_bytes; }

    TEST_CHECK_(n < 100, "the queue cannot hold all 100 (got %d)", n);
    TEST_CHECK_(overrun == (uint32_t)(100 - n) * 16,
                "overrun_bytes=%u, expected %d x 16", overrun, 100 - n);

    if (n > 0)
    {
        TEST_CHECK(got[0].loss.overrun_bytes == overrun);
        TEST_CHECK_(got[0].seq == 100 - n + 1, "first kept is seq %d", got[0].seq);
    }

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX,
                            icom_network_session_generation(s));
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio asks for a packet it missed; the session replays it from the
 * transmit buffer. */
void test_session_retransmit_request(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* send a tracked CI-V frame, then ask for its sequence back */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));

    mock.retransmit_sequence = 1;   /* first tracked packet on the CI-V socket */
    mock.saw_retransmit_reply = 0;
    mock.ask_retransmit = 1;

    for (waited = 0; waited < 200 && !mock.saw_retransmit_reply; waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(mock.saw_retransmit_reply > 0);
    TEST_MSG("no replay of sequence %d after %d ms", mock.retransmit_sequence,
             waited * 10);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio asks for a run of lost packets as one [first, last] entry; every
 * packet in the run is replayed, not only the first. */
void test_session_retransmit_range(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int i, waited, sequence;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* the stream open is sequence 1, so these go out as 2, 3 and 4 */
    for (i = 0; i < 3; i++)
    {
        TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    }

    mock.retransmit_sequence = 2;
    mock.retransmit_last = 4;
    mock.ask_retransmit = 1;

    /* each frame arrives once as sent and once more as a replay */
    for (waited = 0; waited < 200; waited++)
    {
        if (mock.civ_frames_seen[2] >= 2 && mock.civ_frames_seen[3] >= 2
                && mock.civ_frames_seen[4] >= 2)
        {
            break;
        }

        hl_usleep(10000);
    }

    for (sequence = 2; sequence <= 4; sequence++)
    {
        TEST_CHECK_(mock.civ_frames_seen[sequence] >= 2,
                    "sequence %d arrived %d times, want a replay too", sequence,
                    mock.civ_frames_seen[sequence]);
    }

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio asks for packets the session no longer holds, here pushed out of
 * the transmit buffer by newer ones. Each is answered with an idle of its
 * sequence: the radio holds back what came after it until it has every
 * sequence, so without an answer it would wait for as long as the stream
 * lasts. */
void test_session_retransmit_dropped(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int i, answered = 0, waited, sequence;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* The stream open is sequence 1 and the frames follow from 2; a full
     * buffer later, 1 to 4 are no longer held. Each reply is read before the
     * next frame goes out, as a client does: a burst of replies overflows a
     * small socket buffer (Linux), and the request can be lost with them. */
    for (i = 0; i < ICOM_NETWORK_SEQBUF_MAX + 3; i++)
    {
        uint8_t rx[64];

        answered += icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd)
                    && icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0;
    }

    TEST_CHECK(answered == ICOM_NETWORK_SEQBUF_MAX + 3);

    mock.retransmit_sequence = 2;
    mock.retransmit_last = 4;
    mock.ask_retransmit = 1;

    for (waited = 0; waited < 200; waited++)
    {
        if (mock.civ_idles_seen[2] && mock.civ_idles_seen[3]
                && mock.civ_idles_seen[4])
        {
            break;
        }

        hl_usleep(10000);
    }

    for (sequence = 2; sequence <= 4; sequence++)
    {
        TEST_CHECK_(mock.civ_idles_seen[sequence] == 1,
                    "sequence %d answered by %d idles, want 1", sequence,
                    mock.civ_idles_seen[sequence]);
    }

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A request for packets not sent yet gets no idle: the radio would take it
 * for that sequence and drop the real packet when it comes. */
void test_session_retransmit_not_sent(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* the stream open is sequence 1, so this goes out as 2 */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));

    /* ask for 3 and 4 first, then for 2: once 2 is replayed, the answer to
     * the first request has come too */
    mock.retransmit_sequence = 3;
    mock.retransmit_last = 4;
    mock.ask_retransmit = 1;

    for (waited = 0; waited < 200 && mock.ask_retransmit; waited++)
    {
        hl_usleep(10000);
    }

    mock.retransmit_sequence = 2;
    mock.retransmit_last = 0;
    mock.ask_retransmit = 1;

    for (waited = 0; waited < 200 && mock.civ_frames_seen[2] < 2; waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK_(mock.civ_frames_seen[2] >= 2, "sequence 2 not replayed");
    TEST_CHECK_(mock.civ_idles_seen[3] == 0 && mock.civ_idles_seen[4] == 0,
                "idles for unsent 3 and 4: %d and %d", mock.civ_idles_seen[3],
                mock.civ_idles_seen[4]);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio pings the client; the client must answer, or the radio concludes
 * the session is gone. Only the reply direction was exercised before. */
void test_session_ping_request(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.saw_ping_reply = 0;
    mock.ask_ping = 1;

    for (waited = 0; waited < 200 && !mock.saw_ping_reply; waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(mock.saw_ping_reply);
    TEST_MSG("client did not answer the ping request within %d ms", waited * 10);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Repeated connect/disconnect against one radio. The radio holds the CI-V and
 * audio streams open for its own timeout if the client disconnects untidily,
 * and then refuses a quick reconnect -- which is why disconnect() closes the
 * streams before stopping the threads that answer retransmit requests. */
void test_session_reconnect_cycles(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];
    int cycle;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");

    for (cycle = 0; cycle < 5; cycle++)
    {
        struct icom_network_session *s = icom_network_session_alloc(&config);

        TEST_ASSERT(s != NULL);
        TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
        TEST_MSG("cycle %d failed to connect", cycle);

        TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
        TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);
        TEST_MSG("cycle %d got no CI-V response", cycle);

        icom_network_session_disconnect(s);
        icom_network_session_free(s);
    }

    mock_stop(&mock);
}

/* Disconnecting with a command still in flight -- the response never read --
 * must not wedge the next session. */
void test_session_reconnect_after_dirty_close(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t cmd[] = { 0xfe, 0xfe, 0x98, 0xe0, 0x03, 0xfd };
    uint8_t rx[256];

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    /* send, then walk away without reading the reply */
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    icom_network_session_disconnect(s);
    icom_network_session_free(s);

    /* the next session must be clean: the stale reply from the previous one is
     * drained at connect rather than mistaken for this session's answer */
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(icom_network_civ_send(s, cmd, sizeof(cmd)) == (int)sizeof(cmd));
    TEST_CHECK(icom_network_civ_recv(s, rx, sizeof(rx), 1000) > 0);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Freeing a session that never connected must not touch uninitialised state.
 * The per-socket mutexes are created in session_alloc and destroyed in
 * session_free precisely so this path cannot destroy a mutex that was never
 * initialised -- creating them in socket_open would reintroduce that. */
void test_session_free_without_connect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    icom_network_session_free(s);          /* never connected */

    /* and a session whose connect failed: nothing is listening on this port */
    config.control_port = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_CHECK(icom_network_session_connect(s) != RIG_OK);
    icom_network_session_free(s);

    mock_stop(&mock);
}

/* A radio that stops answering must be noticed, not pinged at forever. */
void test_session_liveness_timeout(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;  /* the configurable floor */

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_CHECK(icom_network_session_is_valid(s));

    mock.go_silent = 1;

    for (waited = 0; waited < 300 && icom_network_session_is_valid(s); waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(!icom_network_session_is_valid(s));
    TEST_MSG("still valid after %d ms of silence", waited * 10);
    TEST_CHECK(icom_network_session_loss_reason(s) == RIG_COMM_REASON_LINK_TIMEOUT);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* A healthy session must never trip the liveness check. */
void test_session_liveness_no_false_positive(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int i;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    /* Comfortably above the 500 ms keepalive interval: a threshold at the ping
     * cadence would trip on ordinary jitter, which is why set_conf enforces a
     * floor. */
    config.liveness_timeout_ms = 2000;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* several times the threshold, with the mock answering normally */
    for (i = 0; i < 60; i++)
    {
        hl_usleep(100000);
        TEST_ASSERT(icom_network_session_is_valid(s));
    }

    TEST_CHECK(icom_network_session_loss_reason(s) == RIG_COMM_REASON_NONE);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* The radio announcing a disconnect is reported as such, not as a timeout --
 * the distinction tells an operator whether someone else took the radio. */
void test_session_peer_disconnect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.announce_disconnect = 1;

    for (waited = 0; waited < 200 && icom_network_session_is_valid(s); waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(!icom_network_session_is_valid(s));
    TEST_CHECK(icom_network_session_loss_reason(s)
               == RIG_COMM_REASON_PEER_DISCONNECT);
    TEST_MSG("reason was %u", icom_network_session_loss_reason(s));

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* With the liveness check disabled the session is never lost on its own, which is
 * the pre-existing behaviour and must remain available. */
void test_session_liveness_disabled(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int i;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 0;    /* disabled */

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.go_silent = 1;

    for (i = 0; i < 15; i++) { hl_usleep(100000); }

    TEST_CHECK(icom_network_session_is_valid(s));
    TEST_MSG("session lost despite the check being disabled");

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Opt-in reconnect: the radio goes away and comes back, and the session
 * re-establishes itself without the caller doing anything. */
void test_session_auto_reconnect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    config.auto_reconnect = 1;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    mock.go_silent = 1;

    for (waited = 0; waited < 300 && icom_network_session_is_valid(s); waited++)
    {
        hl_usleep(10000);
    }

    TEST_ASSERT(!icom_network_session_is_valid(s));

    /* radio comes back */
    mock.go_silent = 0;

    for (waited = 0; waited < 800 && !icom_network_session_is_valid(s); waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(icom_network_session_is_valid(s));
    TEST_MSG("not re-established after %d ms", waited * 10);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

struct reconnect_observer
{
    struct mock_server *mock;
    struct icom_network_session *session;
    HAMLIB_ATOMIC unsigned lost_generation;
    HAMLIB_ATOMIC unsigned recovered_generation;
    unsigned interrupted_generation;
    int recovery_after_loss;
    int timed_out;
};

static void inject_immediate_disconnect(struct icom_network_session *s,
        void *ctx)
{
    struct reconnect_observer *o = ctx;

    if (o == NULL || o->interrupted_generation) { return; }

    /* Hold this worker's pending recovery until the control worker has
     * actually published a disconnect for the same connection. */
    o->interrupted_generation = icom_network_session_generation(s);
    o->mock->announce_disconnect = 1;

    for (int i = 0; i < 500; i++)
    {
        if (o->lost_generation == o->interrupted_generation) { return; }

        hl_usleep(10000);
    }

    o->timed_out = 1;
}

static void observe_reconnect(void *arg, unsigned reason)
{
    struct reconnect_observer *o = arg;
    unsigned generation = icom_network_session_generation(o->session);

    if (reason == RIG_COMM_REASON_PEER_DISCONNECT)
    {
        o->lost_generation = generation;
    }
    else if (reason == RIG_COMM_REASON_NONE)
    {
        if (generation == o->interrupted_generation) { o->recovery_after_loss = 1; }

        o->recovered_generation = generation;
    }
}

void test_session_recovery_after_immediate_disconnect(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct reconnect_observer observer = { .mock = &mock };
    unsigned initial;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.auto_reconnect = 1;
    observer.session = icom_network_session_alloc(&config);
    TEST_ASSERT(observer.session != NULL);
    icom_network_session_set_lost_cb(observer.session, observe_reconnect, &observer);
    icom_network_session_test_set_before_recovery_cb(observer.session,
            inject_immediate_disconnect, &observer);
    TEST_ASSERT(icom_network_session_connect(observer.session) == RIG_OK);
    initial = icom_network_session_generation(observer.session);
    mock.announce_disconnect = 1;

    /* Recovery of the following generation proves that the earlier
     * reconnect finished dispatching all of its notifications. */
    for (int i = 0; i < 1500 && observer.recovered_generation != initial + 2; i++)
    {
        hl_usleep(10000);
    }

    icom_network_session_free(observer.session);
    mock_stop(&mock);
    TEST_CHECK(!observer.timed_out);
    TEST_CHECK(observer.interrupted_generation == initial + 1);
    TEST_CHECK(observer.lost_generation == initial + 1);
    TEST_CHECK(observer.recovered_generation == initial + 2);
    TEST_CHECK(!observer.recovery_after_loss);
}

/* The lost callback reports recovery (RIG_COMM_REASON_NONE) once the reconnect
 * has finished and released the transport, which is when an application may
 * use the session again. */
static void note_recovered(void *ctx, unsigned reason)
{
    if (reason == RIG_COMM_REASON_NONE) { *(HAMLIB_ATOMIC int *)ctx = 1; }
}

/* A re-established session is a new connection, and the audio users of the old
 * one are not carried over: their calls are refused with the reason the old
 * connection ended, their leaving does not stop the new flow, and they do not
 * count against the one receiver the new flow allows. */
void test_session_reconnect_refuses_old_audio_users(void)
{
    static const uint16_t script[] = { 7 };
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    uint8_t rx[2048];
    unsigned old_gen = 0, new_gen = 0, reason = RIG_COMM_REASON_NONE;
    HAMLIB_ATOMIC int recovered = 0;
    int waited, n;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.liveness_timeout_ms = 1000;
    config.auto_reconnect = 1;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    icom_network_session_set_lost_cb(s, note_recovered, (void *)&recovered);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, &old_gen)
                == RIG_OK);
    TEST_ASSERT(icom_network_audio_recv(s, old_gen, rx, sizeof(rx), 1000, NULL)
                > 0);

    mock.go_silent = 1;

    for (waited = 0; waited < 300 && icom_network_session_is_valid(s); waited++)
    {
        hl_usleep(10000);
    }

    TEST_ASSERT(!icom_network_session_is_valid(s));
    mock.go_silent = 0;

    for (waited = 0; waited < 800 && !recovered; waited++)
    {
        hl_usleep(10000);
    }

    TEST_ASSERT_(recovered, "not re-established after %d ms", waited * 10);
    TEST_CHECK(icom_network_session_generation(s) != old_gen);

    /* The old connection's user is refused, with the reason it ended. */
    TEST_CHECK(!icom_network_session_is_current(s, old_gen, &reason));
    TEST_CHECK_(reason == RIG_COMM_REASON_LINK_TIMEOUT, "reason %u", reason);
    n = icom_network_audio_recv(s, old_gen, rx, sizeof(rx), 100, NULL);
    TEST_CHECK_(n == -RIG_EIO, "old recv returned %d", n);
    n = icom_network_audio_send(s, old_gen, rx, 16);
    TEST_CHECK_(n == -RIG_EIO, "old send returned %d", n);

    /* The old receiver does not block a new one... */
    n = icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, &new_gen);
    TEST_ASSERT_(n == RIG_OK, "start on the new connection returned %d", n);
    TEST_CHECK(new_gen == icom_network_session_generation(s));
    TEST_CHECK(icom_network_audio_recv(s, new_gen, rx, sizeof(rx), 1000, NULL)
               > 0);

    /* ...and its leaving does not stop the new flow. */
    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX, old_gen);
    audio_script(&mock, script, 1);
    n = icom_network_audio_recv(s, new_gen, rx, sizeof(rx), 1000, NULL);
    TEST_CHECK_(n == 16, "new flow after the old user left: %d", n);

    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX, new_gen);
    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

/* Audio users are counted: the flow runs while any is joined and stops with
 * the last, there is one receiver at most, and a receiver joining a running
 * flow starts from the audio arriving after it joined. */
void test_session_audio_users(void)
{
    static const uint16_t backlog[] = { 1, 2, 3 };
    static const uint16_t fresh[] = { 4 };
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    struct icom_network_audio_loss loss;
    uint8_t rx[2048];
    unsigned gen = 0;
    int n;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* A transmitter starts the flow; what it receives queues unread. */
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX, &gen)
                == RIG_OK);
    audio_script(&mock, backlog, 3);
    hl_usleep(300000);

    /* The receiver starts after that backlog, at the next payload. */
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, NULL)
                == RIG_OK);
    TEST_CHECK(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_RX, NULL)
               == -RIG_EINVAL);
    audio_script(&mock, fresh, 1);
    n = icom_network_audio_recv(s, gen, rx, sizeof(rx), 1000, &loss);
    TEST_CHECK_(n == 16 && rx[0] == 4, "got %d bytes, first sample %d", n,
                n > 0 ? rx[0] : -1);
    TEST_CHECK(loss.lost_packets == 0 && loss.overrun_bytes == 0);

    /* The flow outlives the receiver while the transmitter remains. */
    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_RX, gen);
    TEST_CHECK(icom_network_audio_send(s, gen, rx, 16) == 16);

    /* The last user stops it. */
    icom_network_audio_stop(s, ICOM_NETWORK_AUDIO_TX, gen);
    TEST_CHECK(icom_network_audio_send(s, gen, rx, 16) == -RIG_EINVAL);

    icom_network_session_disconnect(s);
    icom_network_session_free(s);
    mock_stop(&mock);
}

void test_session_failed_reconnect_does_not_send_stale_token_remove(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int waited;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    icom_network_session_disconnect(s);

    for (waited = 0; waited < 500 && !mock.saw_ctrl_disconnect; waited++)
    {
        hl_usleep(10000);
    }

    TEST_ASSERT(mock.saw_ctrl_disconnect == 1 && mock.saw_token_remove == 1);
    mock.login_error = 0xfeffffffu;
    TEST_CHECK(icom_network_session_connect(s) == -RIG_ESECURITY);

    /* Each attempt ends by sending DISCONNECT on the same loopback socket
     * as its removal. Let the mock consume both attempts before counting. */
    for (waited = 0; waited < 500 && mock.saw_ctrl_disconnect < 2; waited++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(mock.saw_ctrl_disconnect == 2);
    TEST_CHECK(mock.saw_token_remove == 1);

    icom_network_session_free(s);
    mock_stop(&mock);
}

void test_session_cancelled_reconnect_replays_token_remove(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    int previous_removes;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    config.auto_reconnect = 1;
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);

    /* The next handshake owns a token, but cannot start its control worker
     * until the mock grants the connection-info request. */
    mock.saw_connection_info = 0;
    mock.hold_connection_info_reply = 1;
    mock.announce_disconnect = 1;

    for (int i = 0; i < 1000 && !mock.saw_connection_info; i++)
    {
        hl_usleep(10000);
    }

    TEST_ASSERT(mock.saw_connection_info);
    previous_removes = mock.saw_token_remove;
    mock.request_token_remove_replay = 1;
    icom_network_session_disconnect(s);

    for (int i = 0; i < 500 && mock.saw_ctrl_disconnect < 2; i++)
    {
        hl_usleep(10000);
    }

    TEST_CHECK(mock.saw_ctrl_disconnect == 2);
    TEST_CHECK(!mock.request_token_remove_replay);
    TEST_CHECK(mock.saw_token_remove == previous_removes + 2);

    icom_network_session_free(s);
    mock_stop(&mock);
}

void test_session_startup_failure_replays_stream_and_token_close(void)
{
    for (int worker = 0; worker <= 2; worker++)
    {
        struct mock_server mock;
        struct icom_network_session_config config;
        struct icom_network_session *s;

        mock_start(&mock);
        capability_config(&config, &mock, "IC-7610");
        s = icom_network_session_alloc(&config);
        TEST_ASSERT(s != NULL);
        mock.request_civ_close_replay = 1;
        mock.request_token_remove_replay = 1;

        if (worker == 1)
        {
            icom_network_session_test_fail_thread_start(s,
                    ICOM_NETWORK_ROLE_CONTROL);
        }
        else if (worker == 2)
        {
            icom_network_session_test_fail_thread_start(s,
                    ICOM_NETWORK_ROLE_CIV);
        }

        TEST_CHECK(icom_network_session_connect(s) == (worker ? -RIG_EIO : RIG_OK));
        icom_network_session_free(s);

        for (int i = 0; i < 500 &&
                (!mock.saw_civ_close_replay || mock.saw_token_remove < 2); i++)
        {
            hl_usleep(10000);
        }

        mock_stop(&mock);
        TEST_CHECK_(mock.saw_civ_close_replay, "CI-V close replay, worker %d", worker);
        TEST_CHECK_(mock.saw_token_remove == 2, "token removal replay, worker %d", worker);
    }
}

#ifndef _WIN32
static void check_session_sockets(const struct mock_server *mock, unsigned expected)
{
    unsigned control = 0, civ = 0, audio = 0;
    long fd_limit = sysconf(_SC_OPEN_MAX);

    TEST_ASSERT(fd_limit > 0 && fd_limit <= INT_MAX);

    for (int fd = 0; fd < fd_limit; fd++)
    {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);

        if (getpeername(fd, (struct sockaddr *)&peer, &len) != 0
                || peer.sin_family != AF_INET
                || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
        {
            continue;
        }

        uint16_t port = ntohs(peer.sin_port);

        if (port == mock->ctrl_port) { control++; }
        else if (port == mock->civ_port) { civ++; }
        else if (port == mock->audio_port) { audio++; }
    }

    TEST_CHECK_(control == expected, "%u control sockets, expected %u", control, expected);
    TEST_CHECK_(civ == expected, "%u CI-V sockets, expected %u", civ, expected);
    TEST_CHECK_(audio == expected, "%u audio sockets, expected %u", audio, expected);
}

void test_session_repeated_disconnect_and_failed_connect_do_not_leak_fds(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;

    mock_start(&mock);
    capability_config(&config, &mock, "IC-7610");
    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    check_session_sockets(&mock, 0);

    for (int cycle = 0; cycle < 2; cycle++)
    {
        mock.status_error = 0;
        TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
        check_session_sockets(&mock, 1);
        icom_network_session_disconnect(s);
        check_session_sockets(&mock, 0);

        /* Before the status reply assigns the data ports, all three client
         * sockets point at the mock's control port. */
        mock.status_error = 0xffffffffu;
        TEST_CHECK(icom_network_session_connect(s) == -RIG_EPROTO);
        check_session_sockets(&mock, 0);
    }

    icom_network_session_free(s);
    mock_stop(&mock);
}
#endif

/* A receive-side error recorded on the shared audio socket must not make a
 * locally successful TX audio send report -RIG_EIO, nor clear the socket error
 * flag that classifies sustained audio silence as SOCKET_ERROR. */
void test_session_audio_send_succeeds_despite_receive_error(void)
{
    struct mock_server mock;
    struct icom_network_session_config config;
    struct icom_network_session *s;
    unsigned gen = 0;
    uint8_t first[16], second[16];
    int waited;
    int i;

    for (i = 0; i < (int)sizeof(first); i++)
    {
        first[i] = (uint8_t)(0x20 + i);
        second[i] = (uint8_t)(0x60 + i);
    }

    mock_start(&mock);
    /* Suppress unsolicited startup audio and audio ping replies so the injected
     * audio socket error stays active across both TX sends and the subsequent
     * liveness check. */
    mock.audio_silent_rx = 1;
    capability_config(&config, &mock, "IC-7610");
    config.tx_enable = 1;
    config.liveness_timeout_ms = 60000;

    s = icom_network_session_alloc(&config);
    TEST_ASSERT(s != NULL);
    TEST_ASSERT(icom_network_session_connect(s) == RIG_OK);
    TEST_ASSERT(icom_network_audio_start(s, ICOM_NETWORK_AUDIO_TX,
                                         &gen) == RIG_OK);

    icom_network_session_test_fail_socket(s, ICOM_NETWORK_ROLE_AUDIO,
                                          TEST_HARD_SOCKET_ERROR);

    TEST_CHECK(icom_network_audio_send(s, gen, first, sizeof(first))
               == (int)sizeof(first));
    TEST_CHECK(icom_network_audio_send(s, gen, second, sizeof(second))
               == (int)sizeof(second));

    for (i = 0; i < 2000 && (mock.audio_tx_packets < 2
                             || mock.audio_tx_bytes < (int)(sizeof(first)
                                     + sizeof(second))); i++)
    {
        hl_usleep(1000);
    }

    TEST_CHECK(mock.audio_tx_packets == 2);
    TEST_CHECK(mock.audio_tx_bytes == (int)(sizeof(first) + sizeof(second)));

    if (TEST_CHECK(mock.tx_audio_length[0] == sizeof(first)))
    {
        TEST_CHECK(memcmp(mock.tx_audio[0], first, sizeof(first)) == 0);
    }

    if (TEST_CHECK(mock.tx_audio_length[1] == sizeof(second)))
    {
        TEST_CHECK(memcmp(mock.tx_audio[1], second, sizeof(second)) == 0);
    }

    TEST_CHECK(icom_network_session_is_valid(s));

    /* Successful TX sends must not clear the audio socket error: once the
     * audio socket stays silent past liveness_timeout_ms, the session still
     * ends with SOCKET_ERROR rather than LINK_TIMEOUT. */
    icom_network_session_test_age_socket(s, ICOM_NETWORK_ROLE_AUDIO,
                                         config.liveness_timeout_ms + 5000);
    waited = wait_lost(s, 3000);
    TEST_CHECK_(waited >= 0,
                "session stayed valid after silent failing audio socket");
    TEST_CHECK_(icom_network_session_loss_reason(s) == RIG_COMM_REASON_SOCKET_ERROR,
                "reason %u, expected SOCKET_ERROR",
                icom_network_session_loss_reason(s));

    icom_network_session_free(s);
    mock_stop(&mock);
}

TEST_LIST =
{
    { "handshake_and_civ_roundtrip", test_session_handshake_and_civ_roundtrip },
    { "stale_frame_drain",           test_session_stale_frame_drain },
    { "async_routing",               test_session_async_routing },
    { "async_long_frame",            test_session_async_long_frame },
    { "audio_rx",                    test_session_audio_rx },
    { "failed_connect_releases_slot", test_session_failed_connect_releases_slot },
    { "login_credentials_rejected", test_session_login_credentials_rejected },
    { "login_unknown_rejection", test_session_login_unknown_rejection },
    { "handshake_recovers_lost_reply", test_session_handshake_recovers_lost_reply },
    { "handshake_recovers_lost_first_reply", test_session_handshake_recovers_lost_first_reply },
    { "audio_window0_gap",           test_session_audio_window0_gap },
    { "audio_window0_late_dropped",  test_session_audio_window0_late_dropped },
    { "audio_window_reorders",       test_session_audio_window_reorders },
    { "audio_window_retransmit_recovers", test_session_audio_window_retransmit_recovers },
    { "audio_window_gives_up",       test_session_audio_window_gives_up },
    { "audio_wait_follows_the_retry", test_session_audio_wait_follows_the_retry },
    { "audio_retry_after_lost_resend", test_session_audio_retry_after_lost_resend },
    { "audio_retry_without_traffic", test_session_audio_retry_without_traffic },
    { "audio_queue_overflow_reported", test_session_audio_queue_overflow_reported },
    { "capability_name_is_echoed",   test_session_capability_name_is_echoed },
    { "capability_select_by_name",   test_session_capability_select_by_name },
    { "capability_select_by_index",  test_session_capability_select_by_index },
    { "capability_no_match",         test_session_capability_no_match },
    { "capability_index_out_of_range", test_session_capability_index_out_of_range },
    { "capability_rate_rejected",    test_session_capability_rate_rejected },
    { "capability_tx_suppressed",    test_session_capability_tx_suppressed },
    { "sequence_resync",             test_session_sequence_resync },
    { "civ_reply_with_management_length", test_session_civ_reply_with_management_length },
    { "civ_idles_not_requested",     test_session_civ_idles_not_requested },
    { "civ_duplicate_dropped",       test_session_civ_duplicate_dropped },
    { "civ_reply_after_left_over_packet", test_session_civ_reply_after_left_over_packet },
    { "civ_reply_after_packet_for_previous_client", test_session_civ_reply_after_packet_for_previous_client },
    { "civ_silence_is_link_timeout", test_session_civ_silence_is_link_timeout },
    { "civ_pings_alone_are_link_timeout", test_session_civ_pings_alone_are_link_timeout },
#ifndef __MINGW32__
    { "civ_send_after_shutdown", test_session_civ_send_after_shutdown },
    { "high_audio_descriptor", test_session_high_audio_descriptor },
#endif
    { "civ_port_refusing_is_socket_error", test_session_civ_port_refusing_is_socket_error },
    { "injected_socket_error_is_socket_error", test_session_injected_socket_error_is_socket_error },
    { "socket_error_wins_over_a_silent_link", test_session_socket_error_wins_over_a_silent_link },
    { "transient_socket_error_is_not_a_failure", test_session_transient_socket_error_is_not_a_failure },
    { "socket_errors_respect_liveness_disabled", test_session_socket_errors_respect_liveness_disabled },
    { "free_during_reconnect_handshake", test_session_free_during_reconnect_handshake },
    { "free_during_reconnect_backoff", test_session_free_during_reconnect_backoff },
    { "civ_send_during_reconnect",   test_session_civ_send_during_reconnect },
#ifdef __MINGW32__
    { "starts_winsock",              test_session_starts_winsock },
#endif
    { "retransmit_request",          test_session_retransmit_request },
    { "retransmit_range",            test_session_retransmit_range },
    { "retransmit_dropped",          test_session_retransmit_dropped },
    { "retransmit_not_sent",         test_session_retransmit_not_sent },
    { "ping_request",                test_session_ping_request },
    { "reconnect_cycles",            test_session_reconnect_cycles },
    { "reconnect_after_dirty_close", test_session_reconnect_after_dirty_close },
    { "free_without_connect",        test_session_free_without_connect },
    { "liveness_timeout",            test_session_liveness_timeout },
    { "liveness_no_false_positive",  test_session_liveness_no_false_positive },
    { "liveness_disabled",           test_session_liveness_disabled },
    { "peer_disconnect",             test_session_peer_disconnect },
    { "auto_reconnect",              test_session_auto_reconnect },
    { "recovery_after_immediate_disconnect", test_session_recovery_after_immediate_disconnect },
    { "reconnect_refuses_old_audio_users", test_session_reconnect_refuses_old_audio_users },
    { "audio_users",                 test_session_audio_users },
    { "failed_reconnect_does_not_send_stale_token_remove", test_session_failed_reconnect_does_not_send_stale_token_remove },
    { "cancelled_reconnect_replays_token_remove", test_session_cancelled_reconnect_replays_token_remove },
    { "startup_failure_replays_stream_and_token_close", test_session_startup_failure_replays_stream_and_token_close },
#ifndef _WIN32
    { "repeated_disconnect_and_failed_connect_do_not_leak_fds", test_session_repeated_disconnect_and_failed_connect_do_not_leak_fds },
#endif
    { "audio_send_succeeds_despite_receive_error", test_session_audio_send_succeeds_despite_receive_error },
    { "audio_retry", test_session_audio_retry },
    { "audio_retry_replay", test_session_audio_retry_replay },
    { "audio_retry_disconnect", test_session_audio_retry_disconnect },
    { NULL, NULL }
};
