/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A1 wire fixtures are independent of the backend's framing implementation. */
#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif
#if defined(_WIN32) && defined(HAVE_K4_OPENSSL)
#include <winsock2.h>
#endif
#include "acutest.h"
#include "test_debug.h"

#ifdef HAVE_K4_OPENSSL
#include "stream_tx_lead.h"
#include "k4_network.h"

static void test_tcp_first_send_position(void)
{
    /* Three variable-sized Opus packets share the connection with CAT.
     * The first two have left TCP. The third is only partially sent. */
    const uint64_t base = UINT64_C(1) << 33;
    struct k4_opus_backlog backlog = {0};
    k4_opus_backlog_push(&backlog, base + 90);
    k4_opus_backlog_push(&backlog, base + 270);
    k4_opus_backlog_push(&backlog, base + 390);
    uint64_t submitted = base + 400;
    int queued;
    TEST_ASSERT(k4_tcp_unsent(submitted, base + 300, 0, &queued) == RIG_OK);
    TEST_CHECK(queued == 100);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, submitted, queued) == K4_TX_FRAME_MS);

    /* Retransmitting data cannot retire the rest of that packet. */
    TEST_ASSERT(k4_tcp_unsent(submitted, base + 400, 100, &queued) == RIG_OK);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, submitted, queued) == K4_TX_FRAME_MS);
    TEST_ASSERT(k4_tcp_unsent(submitted, base + 500, 100, &queued) == RIG_OK);
    TEST_CHECK(queued == 0);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, submitted, queued) == 0);
}

static void test_tx_lead_send_deadline_matches_admission(void)
{
    const uint32_t rate = 12000;

    struct stream_tx_lead guard = { .lead_ms = 100, .started = 1, .epoch_ms = 1000 };
    TEST_CHECK(stream_tx_lead_deadline(&guard, 0, 240) == 0);
    TEST_CHECK(stream_tx_lead_wait(&guard, 1000, 0, 240) == 0);
    guard.lead_ms = -100;
    TEST_CHECK(stream_tx_lead_deadline(&guard, rate, 240) == 0);
    TEST_CHECK(stream_tx_lead_wait(&guard, 1000, rate, 240) == 0);

    for (int lead = 100; lead <= 200; lead += 100)
    {
        struct stream_tx_lead timeline = { .lead_ms = lead, .started = 1,
            .epoch_ms = 1000, .frames = 0
        };
        int64_t send_deadline = stream_tx_lead_deadline(&timeline, rate, 0);
        TEST_CHECK(send_deadline == 1040);
        TEST_CHECK(stream_tx_lead_wait(&timeline, 1039, rate, 240) == 0);
        TEST_CHECK(stream_tx_lead_wait(&timeline, 1040, rate, 240) == -1);

        stream_tx_lead_admitted(&timeline, 1010);
        timeline.frames = lead * 12;
        send_deadline = stream_tx_lead_deadline(&timeline, rate, timeline.frames);
        TEST_CHECK(send_deadline == 1010 + lead);
        /* Advance 58 ms from first admission. Three 20 ms frames are due
         * against the original epoch; the fourth must wait until 1080. */
        struct stream_tx_lead stalled = timeline;
        for (int i = 0; i < 3; ++i)
        {
            TEST_CHECK(stream_tx_lead_wait(&stalled, 1068, rate, 240) == 0);
            stalled.frames += 240;
        }

        TEST_CHECK(stream_tx_lead_wait(&stalled, 1068, rate, 240) == 12);
        TEST_CHECK(stream_tx_lead_wait(&stalled, 1080, rate, 240) == 0);

        /* These two pauses exceeded the 100 ms lead on macOS CI. */
        const int pauses[] = {123, 160};
        for (size_t i = 0; i < sizeof(pauses) / sizeof(pauses[0]); ++i)
        {
            TEST_CHECK(stream_tx_lead_wait(&timeline, 1010 + pauses[i], rate, 240)
                       == (lead == 100 ? -1 : 0));
        }

        TEST_CHECK(stream_tx_lead_wait(&timeline, send_deadline - 20, rate, 240) == 0);
        TEST_CHECK(stream_tx_lead_wait(&timeline, send_deadline - 1, rate, 240) == 0);
        TEST_CHECK(stream_tx_lead_wait(&timeline, send_deadline, rate, 240) == -1);
    }
}

#endif

#if !defined(HAVE_K4_OPENSSL)
static void unavailable(void)
{
    TEST_ASSERT(rig_load_backend("kenwood") == RIG_OK);
    TEST_ASSERT(rig_get_caps(RIG_MODEL_K4) != NULL);
    TEST_CHECK(rig_get_caps(RIG_MODEL_K4NET) == NULL);
}
TEST_LIST = {{"unavailable", unavailable}, {NULL, NULL}};
#elif defined(_WIN32)
#include <string.h>

static void win32_config_smoke(void)
{
    RIG *rig = rig_init(RIG_MODEL_K4NET);
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "net_password"),
                            "tester") == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em0") == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_transport"),
                            "udp") == RIG_OK);
    char val[64] = "";
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_audio_format"),
                             val, sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "em0") == 0);
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_transport"),
                             val, sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "udp") == 0);
    rig_cleanup(rig);
}
static void win32_tcp_pending_bytes(void)
{
    WSADATA wsa;
    TEST_ASSERT(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKET sender = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    TEST_ASSERT(listener != INVALID_SOCKET && sender != INVALID_SOCKET);
    int receive_buffer = 8192, send_buffer = 128 * 1024;
    TEST_ASSERT(setsockopt(listener, SOL_SOCKET, SO_RCVBUF,
                           (const char *)&receive_buffer, sizeof(receive_buffer)) == 0);
    TEST_ASSERT(setsockopt(sender, SOL_SOCKET, SO_SNDBUF,
                           (const char *)&send_buffer, sizeof(send_buffer)) == 0);
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    TEST_ASSERT(bind(listener, (struct sockaddr *)&address, length) == 0);
    TEST_ASSERT(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    TEST_ASSERT(listen(listener, 1) == 0);
    TEST_ASSERT(connect(sender, (struct sockaddr *)&address, length) == 0);
    SOCKET receiver = accept(listener, NULL, NULL);
    TEST_ASSERT(receiver != INVALID_SOCKET);
    uint64_t retransmitted = 0;
    int queued = -1;
    int rc = k4_network_tcp_queued(sender, 0, &retransmitted, &queued);

    if (rc == -RIG_ENAVAIL)
    {
        TEST_MSG("TCP output-queue statistics unavailable on this Windows version");
    }
    else
    {
        TEST_ASSERT(rc == RIG_OK && queued == 0);
        u_long nonblocking = 1;
        TEST_ASSERT(ioctlsocket(sender, FIONBIO, &nonblocking) == 0);
        char data[1024] = {0};
        uint64_t submitted = 0;

        for (;;)
        {
            int n = send(sender, data, sizeof(data), 0);

            if (n == SOCKET_ERROR)
            {
                TEST_ASSERT(WSAGetLastError() == WSAEWOULDBLOCK);
                break;
            }

            TEST_ASSERT(n > 0 && submitted < 4 * 1024 * 1024);
            submitted += (unsigned)n;
        }

        TEST_ASSERT(k4_network_tcp_queued(sender, submitted, &retransmitted,
                                          &queued) == RIG_OK);
        TEST_CHECK(queued > receive_buffer);
        DWORD timeout = 5000;
        TEST_ASSERT(setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO,
                               (const char *)&timeout, sizeof(timeout)) == 0);
        uint64_t received = 0;

        while (received < submitted)
        {
            int n = recv(receiver, data, sizeof(data), 0);
            TEST_ASSERT(n > 0);
            received += (unsigned)n;
        }

        DWORD start = GetTickCount();

        do
        {
            TEST_ASSERT(k4_network_tcp_queued(sender, submitted, &retransmitted,
                                              &queued) == RIG_OK);

            if (!queued) { break; }

            Sleep(1);
        }
        while (GetTickCount() - start < timeout);

        TEST_CHECK(queued == 0);
    }

    closesocket(receiver);
    closesocket(sender);
    closesocket(listener);
    WSACleanup();
}
TEST_LIST =
{
    {"tx_lead_send_deadline_matches_admission", test_tx_lead_send_deadline_matches_admission},
    {"win32_config_smoke", win32_config_smoke},
    {"tcp_first_send_position", test_tcp_first_send_position},
    {"win32_tcp_pending_bytes", win32_tcp_pending_bytes},
    {NULL, NULL}
};
#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/tcp.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#ifdef HAVE_K4_OPUS
#include <opus.h>
#endif
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "kenwood.h"
#include "elecraft.h"
#include "hamlib/port.h"
#include "stream.h"
#include "rigctld_loopback.h"

#define CAPTURE_BYTES 262144
#define PLAYOUT_SAMPLES (240 * 64)
struct playout
{
    pthread_t thread;
    int started, stop, keyed, lifetime, sequence_valid;
    unsigned char last_sequence;
    size_t next_sample, cursor, limit, capacity;
    int64_t epoch;
    int16_t pending[PLAYOUT_SAMPLES][2], output[PLAYOUT_SAMPLES][2];
    unsigned char present[PLAYOUT_SAMPLES];
    size_t late, overflow, discarded, played;
};

enum { READ_HOLD_MARKER = 1234 };

struct read_hold
{
    pthread_cond_t changed;
    int active, released, error;
};

struct radio
{
    int listener, client, port, stop, reject_auth, bad, authenticated;
    int tx, keys, unkeys, audio_frames, connections, fragmented, sub, settings;
    int stale_power, latency_commands, latency_value;
    long long freq_a, freq_b;
    int split, fa_queries, fb_queries, ft_queries, if_queries, ft_sets, fr_sets,
        fb_sets, fa_sets;
    int reject_frequency_set, rollback_on_set, rollback_on_fa, rollback_pending;
    int delay_fa_readback, omit_fa_readback;
    long long rollback_frequency;
    int stale_frequency, reject_routing, reject_split_enable;
    int query_rejection, stale_rejection, silent_query, hold_pong, held_pongs;
    int identity_queries, drop_identity, power_queries, drop_power_query, fr_queries;
    char power_reply[32], power_set[32];
    int no_pa;
    int power_offs, offset, linked, gain_sets;
    char expected_gain_set[16], gain_reply[16];
    int receiver_gain[2][3], remembered_gain[2], mute_changes[2], lose_restore_reply;
    int noise_blanker[2];
    int mode[2], data_mode[2], passband[2], mode_sets[2], data_sets[2], width_sets[2];
    const char *vox_reply;
    int hold_ptt_reply, waiting_ptt_reply;
    int refuse_tx, invalid_ptt, refuse_rx, invalid_recovery_ptt, audio_after_unkey;
    int off_after_confirmation;
    int ptt_reply_delay_ms[2];
    int transition_reads, pending_transition_reads, ptt_queries,
        hold_after_transition_read;
    int route_dump, sub_off_during_mix;
    int startup_sub3, sub_queries, mix_queries, effects_queries;
    char mix[16];
    unsigned char capture[CAPTURE_BYTES];
    size_t captured;
    size_t opus_packet_lens[1024];
    int opus_packet_count;
    pthread_t thread;
    pthread_mutex_t lock;
    char password_path[80];
    int tls, udp, serial;
    int dtls_cookie_count;
    unsigned char rx_sequence;
    int encode_mode, force_em_reply;
    int prefix_em_report, isolated_em_snapshot, drop_first_em_set, drop_em_query;
    int em_queries;
    int read_stall_ms, stall_done, stall_rx_frames, receive_window;
    struct read_hold *read_hold;
    int hold_audio, audio_held;
    struct playout playout;
    SSL_CTX *tls_context;
    SSL *tls_socket;
};

static const char tester_digest[] =
    "0f06140de701f4106c3e66bf3dea1e40637daa0081ee6289cf087c105c78828f50cb3646ce687dcf03a2f795ffaf9285";

static int send_all(int fd, const void *data, size_t n)
{
    const unsigned char *p = data;

    while (n)
    {
        ssize_t count = send(fd, p, n, 0);

        if (count <= 0) { return -1; }

        p += count;
        n -= (size_t)count;
    }

    return 0;
}

static int send_wire(struct radio *m, const unsigned char *p, size_t n)
{
    if (!m->tls_socket) { return send_all(m->client, p, n); }

    while (n)
    {
        int count = SSL_write(m->tls_socket, p, (int)n);

        if (count <= 0)
        {
            int err = SSL_get_error(m->tls_socket, count);

            if (m->udp && (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ))
            { usleep(1000); continue; }

            return -1;
        }

        p += count;
        n -= (size_t)count;
    }

    return 0;
}

static unsigned int server_psk(SSL *ssl, const char *identity,
                               unsigned char *key, unsigned int maximum)
{
    struct radio *m = SSL_get_app_data(ssl);
    (void)identity;

    if (m->reject_auth || maximum < 6) { return 0; }

    memcpy(key, "tester", 6);
    return 6;
}

static size_t frame(unsigned char *out, const unsigned char *payload, size_t n)
{
    const unsigned char begin[] = {0xfe, 0xfd, 0xfc, 0xfb};
    const unsigned char end[] = {0xfb, 0xfc, 0xfd, 0xfe};
    memcpy(out, begin, 4);
    out[4] = (unsigned char)(n >> 24);
    out[5] = (unsigned char)(n >> 16);
    out[6] = (unsigned char)(n >> 8);
    out[7] = (unsigned char)n;
    memcpy(out + 8, payload, n);
    memcpy(out + 8 + n, end, 4);
    return n + 12;
}

static int send_payload(struct radio *m, const unsigned char *p, size_t n)
{
    if (m->udp) { return send_wire(m, p, n); }

    unsigned char wire[4096];
    size_t len = frame(wire, p, n);

    if (m->fragmented)
    {
        /* Split inside both markers, length, general header and sample words. */
        for (size_t i = 0; i < len; ++i)
        {
            if (send_wire(m, wire + i, 1)) { return -1; }

            if (i == 1 || i == 5 || i == 9 || i == len - 3) { usleep(3000); }
        }

        return 0;
    }

    return send_wire(m, wire, len);
}

static int cat(struct radio *m, const char *text)
{
    unsigned char payload[1024] = {0, 0, 0};
    size_t n = strlen(text);
    memcpy(payload + 3, text, n);
    return send_payload(m, payload, n + 3);
}

static int audio(struct radio *m, int version)
{
    unsigned char p[] = {1, 1, 0, 1, 4, 0, 0,
                         0x00, 0x80, 0xff, 0x7f,
                         0xff, 0xff, 0x01, 0x00,
                         0xd2, 0x04, 0x2e, 0xfb,
                         0x00, 0x00, 0xff, 0xff
                        };
    size_t n = sizeof(p);
    p[1] = (unsigned char)version;
    p[2] = m->rx_sequence++;

    if (!version) { memmove(p + 6, p + 7, n - 7); --n; }

    return send_payload(m, p, n);
}

static int audio_and_meter_reply(struct radio *m)
{
    if (!m->udp) { return audio(m, 1) || cat(m, "SM0000;"); }

    /* Keep both DTLS records in one datagram so observing the meter reply
     * proves the client has already consumed the preceding audio record. */
    BIO *wire = SSL_get_wbio(m->tls_socket);
    BIO *records = BIO_new(BIO_s_mem());

    if (!records) { return -1; }

    if (!BIO_up_ref(wire)) { BIO_free(records); return -1; }

    SSL_set0_wbio(m->tls_socket, records);
    int rc = audio(m, 1) || cat(m, "SB3;SM0000;");
    char *data;
    long length = BIO_get_mem_data(records, &data);

    if (!rc && (length <= 0 || send(m->client, data, (size_t)length, 0) != length))
    { rc = -1; }

    SSL_set0_wbio(m->tls_socket, wire);
    return rc;
}

static int audio_samples(struct radio *m, unsigned sequence, unsigned samples,
                         int16_t value)
{
    unsigned char payload[7 + 240 * 4] = {1, 1, 0, 1, 0, 0, 0};

    if (!samples || samples > 240) { return -1; }

    payload[2] = (unsigned char)sequence;
    payload[4] = (unsigned char)samples;
    payload[5] = (unsigned char)(samples >> 8);

    for (unsigned i = 0; i < samples * 2; ++i)
    {
        payload[7 + 2 * i] = (unsigned char)value;
        payload[8 + 2 * i] = (unsigned char)((uint16_t)value >> 8);
    }

    return send_payload(m, payload, 7 + samples * 4);
}

static int64_t test_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* This declared peer model has a 100 ms prefill, finite 200 ms lookahead,
 * sequence-indexed silence for missing frames, and flushes audio on RX.
 * These are test assumptions, not measured K4 firmware characteristics. */
static void *playout_clock(void *opaque)
{
    struct radio *m = opaque;

    for (;;)
    {
        pthread_mutex_lock(&m->lock);
        struct playout *p = &m->playout;

        if (p->stop) { pthread_mutex_unlock(&m->lock); return NULL; }

        int64_t elapsed = test_now_ms() - p->epoch;
        size_t due = p->epoch && elapsed > 0 ? (size_t)elapsed * 12 : 0;

        if (due > p->limit) { due = p->limit; }

        while (p->keyed && p->cursor < due)
        {
            size_t i = p->cursor++;

            if (p->present[i])
            {
                p->output[i][0] = p->pending[i][0];
                p->output[i][1] = p->pending[i][1];
                ++p->played;
            }

            p->present[i] = 0;
        }

        pthread_mutex_unlock(&m->lock);
        usleep(1000);
    }
}

static int start_playout(struct radio *m, size_t samples)
{
    if (samples > PLAYOUT_SAMPLES) { return -1; }

    pthread_mutex_lock(&m->lock);
    struct playout *p = &m->playout;
    p->limit = samples;
    p->capacity = 2400;
    int result = pthread_create(&p->thread, NULL, playout_clock, m);

    if (!result) { p->started = 1; }

    pthread_mutex_unlock(&m->lock);
    return result;
}

/* These cases send fixed 20 ms frames; wire sequences position them
 * independently of the sample identities used to check the output. */
static void playout_receive(struct radio *m, const unsigned char *wire,
                            unsigned samples)
{
    struct playout *p = &m->playout;

    if (!p->started) { return; }

    if (!p->sequence_valid)
    {
        p->last_sequence = wire[2];
        p->sequence_valid = 1;
        p->next_sample = 0;
        p->epoch = test_now_ms() + 100;
    }
    else
    {
        unsigned delta = (unsigned char)(wire[2] - p->last_sequence);

        if (!delta || delta > 127) { ++m->bad; return; }

        p->next_sample += (size_t)delta * 240;
        p->last_sequence = wire[2];
    }

    for (unsigned i = 0; i < samples; ++i)
    {
        size_t target = p->next_sample + i;

        if (target < p->cursor) { ++p->late; continue; }

        if (target >= p->cursor + p->capacity || target >= p->limit)
        { ++p->overflow; continue; }

        p->pending[target][0] = (int16_t)(wire[7 + 4 * i] | (unsigned)wire[8 + 4 * i] <<
                                          8);
        p->pending[target][1] = (int16_t)(wire[9 + 4 * i] | (unsigned)wire[10 + 4 * i]
                                          << 8);
        p->present[target] = 1;
    }
}

static void if_reply(char *reply, int split)
{
    memcpy(reply, "IF00010136000     +000000 0006000001 ", 37);
    reply[32] = split ? '1' : '0';
    reply[37] = ';';
    reply[38] = 0;
}

/* Caller holds lock, serializing command replies with injected wire data. */
static void command(struct radio *m, const char *text)
{
    char reply[128] = "";

    if (getenv("RIG_TEST_DEBUG")) { fprintf(stderr, "Mock CAT: %s\n", text); }

    if (m->silent_query == 2 && !strcmp(text, "SNredactionmarker")) { return; }

    if (!strcmp(text, "K4"))
    {
        ++m->identity_queries;
        if (!m->drop_identity) { strcpy(reply, "K40;"); }
    }
    else if (!strcmp(text, "EM"))
    {
        if (++m->em_queries == m->drop_em_query) { return; }

        if (m->isolated_em_snapshot && m->em_queries == 1)
        {
            cat(m, "EM0;");
            return;
        }

        if (m->startup_sub3) { cat(m, "SB3;MXB.B;FX1;"); }

        if (m->route_dump)
        {
            char dump[512];
            size_t n = 0;

            /* An asynchronous RDY dump may outlast subsequent setup commands. */
            for (int i = 0; i < 130; ++i)
            {
                if (i == 4 * 26 + 12)
                {
                    memcpy(dump + n, "EM0;", 4);
                    n += 4;
                    continue;
                }

                dump[n++] = 'A' + i / 26; dump[n++] = 'A' + i % 26; dump[n++] = ';';
            }

            strcpy(dump + n, "SB1;MXA.B;");
            cat(m, dump);
        }

        int mode = m->force_em_reply >= 0 ? m->force_em_reply : m->encode_mode;

        if (m->prefix_em_report)
        {
            snprintf(reply, sizeof(reply), "EM%d;EM%d;", !mode, mode);
        }
        else { snprintf(reply, sizeof(reply), "EM%d;", mode); }
    }
    else if (!strcmp(text, "ID")) { strcpy(reply, "ID017;"); }
    else if (!strcmp(text, "SN")) { snprintf(reply, sizeof(reply), "SN%05d;", m->serial); }
    else if (!strcmp(text, "OM")) { strcpy(reply, m->no_pa ? "OM AXS4;" : "OM APXS4;"); }
    else if (!strcmp(text, "PCX")) { snprintf(reply, sizeof(reply), "%s;", m->power_reply); }
    else if (!strncmp(text, "PC", 2) && strlen(text) == 6)
    { strcpy(m->power_set, text); strcpy(m->power_reply, text); }
    else if ((!strncmp(text, "FA", 2) || !strncmp(text, "FB", 2))
             && strlen(text) == 13)
    {
        if (text[1] == 'A')
        {
            ++m->fa_sets;

            if (m->reject_frequency_set)
            {
                if (m->reject_frequency_set == 2) { m->freq_a = strtoll(text + 2, NULL, 10); }

                strcpy(reply, "ER01;");
            }
            else
            {
                long long previous = m->freq_a;
                m->freq_a = strtoll(text + 2, NULL, 10);

                if (m->rollback_on_set)
                { m->rollback_frequency = previous; m->rollback_on_fa = 1; m->rollback_on_set = 0; }
            }
        }
        else { m->freq_b = strtoll(text + 2, NULL, 10); ++m->fb_sets; }
    }
    else if (!strcmp(text, "FA"))
    {
        ++m->fa_queries;

        if (m->silent_query) { return; }
        if (m->fa_sets && m->omit_fa_readback && !--m->omit_fa_readback) { return; }
        if (m->fa_sets && m->delay_fa_readback && !--m->delay_fa_readback)
        {
            /* The query was sent during the poll window. Its reply arrives
             * after the window but within the network transaction timeout. */
            usleep(600000);
        }

        if (m->query_rejection == 1) { strcpy(reply, "FA?;"); }
        else if (m->query_rejection == 2) { strcpy(reply, "?;"); }
        else if (m->query_rejection == 3) { strcpy(reply, "FA123?;ER59;FA00010136000;"); }
        else if (m->query_rejection == 4) { strcpy(reply, "ER0;ER1;ER01;ER04:VFO B too high?;ER99:Diagnostic detail;FA00010136000;"); }
        else { snprintf(reply, sizeof(reply), "FA%011lld;", m->freq_a); }

        if (m->rollback_on_fa) { m->rollback_pending = 1; m->rollback_on_fa = 0; }

        m->query_rejection = 0;
    }
    else if (!strcmp(text, "FB"))
    { ++m->fb_queries; snprintf(reply, sizeof(reply), "FB%011lld;", m->freq_b); }
    else if (!strncmp(text, "MD", 2) || !strncmp(text, "DT", 2)
             || !strncmp(text, "BW", 2))
    {
        int rx = text[2] == '$';
        int width = *text == 'B';
        int *field = width ? m->passband : text[1] == 'D' ? m->mode : m->data_mode;
        int *sets = width ? m->width_sets : text[1] == 'D' ? m->mode_sets : m->data_sets;
        int prefix = 2 + rx;
        if (text[prefix])
        {
            field[rx] = atoi(text + prefix);
            ++sets[rx];
        }
        else
        { snprintf(reply, sizeof(reply), width ? "%s%04d;" : "%s%d;", text, field[rx]); }
    }
    else if (!strcmp(text, "KS")) { strcpy(reply, "KS020;"); }
    else if (!strcmp(text, "TM")) { strcpy(reply, "TM003000000015;"); }
    else if (!strcmp(text, "UP")) { ++m->freq_a; }
    else if (!strcmp(text, "DN")) { --m->freq_a; }
    else if (!strcmp(text, "UPB")) { ++m->freq_b; }
    else if (!strcmp(text, "DNB")) { --m->freq_b; }
    else if (!strcmp(text, "DV1")) { m->sub = 1; }
    else if (!strcmp(text, "DV0")) {}
    else if (!strcmp(text, "PS"))
    {
        ++m->power_queries;
        if (!m->drop_power_query) { strcpy(reply, "PS1;"); }
    }
    else if (!strcmp(text, "PO")) { strcpy(reply, "PO1100;"); }
    else if (!strcmp(text, "VX")) { snprintf(reply, sizeof(reply), "%s;", m->vox_reply); }
    else if (!strcmp(text, "NB")) { snprintf(reply, sizeof(reply), "NB07%d;", m->noise_blanker[0]); }
    else if (!strcmp(text, "NB$")) { snprintf(reply, sizeof(reply), "NB$14%d2;", m->noise_blanker[1]); }
    else if (!strcmp(text, "NB0") || !strcmp(text, "NB1"))
    { m->noise_blanker[0] = text[2] - '0'; }
    else if (!strcmp(text, "NB$0") || !strcmp(text, "NB$1"))
    { m->noise_blanker[1] = text[3] - '0'; }
    else if (!strcmp(text, "PS0")) { ++m->power_offs; }
    else if (!strcmp(text, "RC")) { m->offset = 0; }
    else if (!strncmp(text, "RO", 2) && strlen(text) == 7
             && (text[2] == '+' || text[2] == '-')
             && strspn(text + 3, "0123456789") == 4)
    { m->offset = atoi(text + 2); }
    else if (!strcmp(text, "LN")) { snprintf(reply, sizeof(reply), "LN%d;", m->linked); }
    else if (!strcmp(text, "LN0") || !strcmp(text, "LN1")) { m->linked = text[2] - '0'; }
    else if (!strcmp(text, m->expected_gain_set)) { ++m->gain_sets; }
    else if (strlen(text) == 2 && !strncmp(text, m->gain_reply, 2))
    { snprintf(reply, sizeof(reply), "%s;", m->gain_reply); }
    else if (!strncmp(text, "AG", 2) || !strncmp(text, "RG", 2) || !strncmp(text, "SQ", 2))
    {
        int control = *text == 'A' ? 0 : *text == 'R' ? 1 : 2;
        int rx = text[2] == '$';
        const char *arg = text + 2 + rx;
        int *gain = &m->receiver_gain[rx][control];

        if (!*arg)
        {
            if (control == 0 && m->lose_restore_reply == 2) { return; }
            snprintf(reply, sizeof(reply), control == 1 ? "%s-%02d;" : "%s%03d;",
                     text, *gain);
        }
        else if (control == 0 && !strcmp(arg, "/"))
        {
            if (*gain) { m->remembered_gain[rx] = *gain; *gain = 0; }
            else { *gain = m->remembered_gain[rx]; }
            ++m->mute_changes[rx];
            if (m->lose_restore_reply) { m->lose_restore_reply = 2; }
        }
        else
        {
            if (control == 0 && *gain)
            { m->remembered_gain[rx] = *gain; ++m->mute_changes[rx]; }
            *gain = atoi(arg + (control == 1));
        }
    }
    else if (!strcmp(text, "BL")) { strcpy(reply, "BL0+00;"); }
    else if (!strcmp(text, "FR")) { ++m->fr_queries; strcpy(reply, "FR0;"); }
    else if (!strcmp(text, "FT"))
    {
        ++m->ft_queries;

        if (m->reject_routing) { strcpy(reply, "FT?;"); }
        else { snprintf(reply, sizeof(reply), "FT%d;", m->split); }
    }
    else if (!strcmp(text, "IF"))
    {
        ++m->if_queries;

        if (m->reject_routing) { strcpy(reply, "IF?;"); }
        else
        {
            char offset[16];
            if_reply(reply, m->split);
            snprintf(offset, sizeof(offset), "%+05d", m->offset);
            memcpy(reply + 18, offset, 5);
        }
    }
    else if (!strcmp(text, "FT0") || !strcmp(text, "FT1"))
    {
        ++m->ft_sets;

        if (text[2] == '1' && m->reject_split_enable) { strcpy(reply, "ER59;"); }
        else { m->split = text[2] == '1'; }
    }
    else if (!strcmp(text, "FR0")) { ++m->fr_sets; m->split = 0; }

    else if (!strcmp(text, "SB")) { ++m->sub_queries; snprintf(reply, sizeof(reply), "SB%d;", m->sub); }
    else if (!strcmp(text, "SB0") || !strcmp(text, "SB1")) { m->sub = text[2] - '0'; }
    else if (!strcmp(text, "MX"))
    {
        ++m->mix_queries;

        if (m->sub_off_during_mix) { m->sub = 0; }

        snprintf(reply, sizeof(reply), "%sMX%s;",
                 m->sub_off_during_mix ? "SB0;" : "", m->mix);
    }
    else if (!strcmp(text, "FX")) { ++m->effects_queries; strcpy(reply, "FX0;"); }
    else if (!strcmp(text, "TQX") && m->hold_ptt_reply) { m->waiting_ptt_reply = 1; }
    else if (!strcmp(text, "TQX") || !strcmp(text, "TQ"))
    {
        ++m->ptt_queries;
        int delay = m->ptt_reply_delay_ms[m->tx];
        m->ptt_reply_delay_ms[m->tx] = 0;

        if (delay) { usleep((useconds_t)delay * 1000); }

        int observed = m->tx;

        if (m->pending_transition_reads > 0) { --m->pending_transition_reads; observed = !m->tx; }

        if (m->invalid_ptt && m->tx) { observed = 2; }

        if (m->invalid_recovery_ptt && m->unkeys) { observed = 2; }

        snprintf(reply, sizeof(reply), "TQ%d;", observed);

        if (observed == 1 && m->off_after_confirmation)
        {
            snprintf(reply, sizeof(reply), "TQ1;%s;",
                     m->off_after_confirmation == 1 ? "TQ0" : "RX");
            m->off_after_confirmation = 0;
            m->tx = 0;
        }

        if (m->hold_after_transition_read) { m->hold_ptt_reply = 1; m->hold_after_transition_read = 0; }
    }
    else if (!strcmp(text, "TX"))
    {
        m->tx = !m->refuse_tx; m->pending_transition_reads = m->transition_reads;
        ++m->keys;

        if (m->playout.started)
        {
            struct playout *p = &m->playout;
            p->keyed = m->tx; p->lifetime = m->keys; p->sequence_valid = 0;
            p->epoch = 0; p->cursor = 0;
            p->late = p->overflow = 0;
            memset(p->output, 0, sizeof(p->output));
        }
    }
    else if (!strcmp(text, "RX"))
    {
        if (!m->refuse_rx)
        {
            m->tx = 0;

            if (m->playout.started)
            {
                m->playout.keyed = 0;

                for (size_t i = 0; i < m->playout.limit; ++i)
                { m->playout.discarded += m->playout.present[i] != 0; }

                memset(m->playout.present, 0, sizeof(m->playout.present));
            }
        }

        m->pending_transition_reads = m->transition_reads; ++m->unkeys;
    }
    else if (!strcmp(text, "PING"))
    {
        if (m->hold_pong) { ++m->held_pongs; return; }

        if (m->rollback_pending)
        {
            m->freq_a = m->rollback_frequency;
            char rollback[32];
            snprintf(rollback, sizeof(rollback), "FA%011lld;", m->freq_a);
            cat(m, rollback);
            m->rollback_pending = 0;
        }

        if (m->stale_rejection) { cat(m, "FA?;?;ER59;"); m->stale_rejection = 0; }

        if (m->stale_frequency) { cat(m, "FA00010136000;FB00010136000;"); m->stale_frequency = 0; }

        if (m->stale_power) { cat(m, "PC001;"); m->stale_power = 0; }

        strcpy(reply, "PONG;");
    }
    else if (!strcmp(text, "SM")) { if (audio_and_meter_reply(m)) { ++m->bad; } }
    else if (strlen(text) == 3 && !strncmp(text, "SL", 2) && text[2] >= '0'
             && text[2] <= '7')
    { ++m->latency_commands; m->latency_value = text[2] - '0'; }
    else if (!strcmp(text, "RDY") || !strcmp(text, "K40") || !strcmp(text, "K22"))
    { ++m->settings; }
    else if (!strcmp(text, "EM0") || !strcmp(text, "EM1")
             || !strcmp(text, "EM2") || !strcmp(text, "EM3"))
    {
        if (m->drop_first_em_set) { m->drop_first_em_set = 0; return; }
        m->encode_mode = text[2] - '0';
        ++m->settings;
    }
    else
    {
        fprintf(stderr, "Unexpected mock CAT command: %s\n", text);
        ++m->bad;
        strcpy(reply, "?;");
    }

    if (reply[0]) { cat(m, reply); }
}

static void receive_payload(struct radio *m, unsigned char *p, size_t n)
{
    if (n < 3) { ++m->bad; return; }

    if (p[0] == 0)
    {
        char text[1024];
        size_t start = 3;

        for (size_t i = 3; i < n; ++i)
            if (p[i] == ';')
            {
                size_t len = i - start;

                if (len >= sizeof(text)) { ++m->bad; return; }

                memcpy(text, p + start, len);
                text[len] = 0;
                command(m, text);
                start = i + 1;
            }

        if (start != n) { ++m->bad; }
    }
    else if (p[0] == 1)
    {
        /* Keep one complete TLS frame outstanding until Halt submits RX. */
        if (m->hold_audio && m->audio_frames)
        {
            int64_t until = test_now_ms() + 5000;
            m->audio_held = 1;

            while (m->hold_audio && !m->stop && test_now_ms() < until)
            {
                pthread_mutex_unlock(&m->lock);
                usleep(1000);
                pthread_mutex_lock(&m->lock);
            }

            if (m->hold_audio) { ++m->bad; }
        }

        if (m->unkeys) { ++m->audio_after_unkey; }

        unsigned samples = n >= 7 ? p[4] | ((unsigned)p[5] << 8) : 0;

        if (m->encode_mode >= 2)
        {
            if (n <= 7 || p[1] != 1 || p[3] != (unsigned char)m->encode_mode || p[6] != 0
                    || samples != 240 || !m->tx || m->captured + n - 7 > CAPTURE_BYTES
                    || m->opus_packet_count >= 1024)
            { ++m->bad; return; }

            memcpy(m->capture + m->captured, p + 7, n - 7);
            m->captured += n - 7;
            m->opus_packet_lens[m->opus_packet_count++] = n - 7;
            ++m->audio_frames;
        }
        else
        {
            if (n < 7 || p[1] != 1 || p[3] != (unsigned char)m->encode_mode || p[6] != 0
                    || !samples || samples > 240
                    || n != 7 + samples * (m->encode_mode == 0 ? 8u : 4u)
                    || !m->tx || m->captured + n - 7 > CAPTURE_BYTES)
            { ++m->bad; return; }

            memcpy(m->capture + m->captured, p + 7, n - 7);
            m->captured += n - 7;
            ++m->audio_frames;

            if (p[3] == 1) { playout_receive(m, p, samples); }
        }
    }
    else { ++m->bad; }
}

static int dtls_cookie_generate(SSL *ssl, unsigned char *cookie,
                                unsigned int *cookie_len)
{
    struct radio *m = SSL_get_app_data(ssl);
    static const unsigned char fixed_cookie[16] = "hamlib-k4-dtls!";
    memcpy(cookie, fixed_cookie, sizeof(fixed_cookie));
    *cookie_len = sizeof(fixed_cookie);
    ++m->dtls_cookie_count;
    return 1;
}

static int dtls_cookie_verify(SSL *ssl, const unsigned char *cookie,
                              unsigned int cookie_len)
{
    (void)ssl;
    static const unsigned char fixed_cookie[16] = "hamlib-k4-dtls!";
    return cookie_len == sizeof(fixed_cookie)
           && memcmp(cookie, fixed_cookie, sizeof(fixed_cookie)) == 0;
}

/* Called between TLS reads with m->lock held. */
static void hold_reader(struct radio *m)
{
    struct read_hold *hold = m->read_hold;

    if (!hold || hold->released || hold->error || !m->audio_frames) { return; }

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    hold->active = 1;
    hold->error = audio_samples(m, m->rx_sequence++, 240, READ_HOLD_MARKER);

    while (!hold->released && !hold->error && !m->stop)
    {
        int rc = pthread_cond_timedwait(&hold->changed, &m->lock, &deadline);
        if (!hold->released) { hold->error = rc; }
    }

    hold->active = 0;
}

static void *serve(void *opaque)
{
    /* A peer-side TLS alert during shutdown must not terminate the fixture. */
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);
    struct radio *m = opaque;
    unsigned char input[8192];
    size_t used = 0;

    if (m->udp)
    {
        for (;;)
        {
            pthread_mutex_lock(&m->lock);
            int stop = m->stop;
            pthread_mutex_unlock(&m->lock);

            if (stop) { return NULL; }

            struct pollfd ready = {m->listener, POLLIN, 0};

            int result = poll(&ready, 1, 50);

            if (result < 0) { return NULL; }

            if (result > 0 && (ready.revents & POLLIN)) { break; }
        }

        if (m->reject_auth == 2) { return NULL; }

        m->tls_context = SSL_CTX_new(DTLS_server_method());

        if (!m->tls_context) { return NULL; }

        SSL_CTX_set_min_proto_version(m->tls_context, DTLS1_2_VERSION);
        SSL_CTX_set_max_proto_version(m->tls_context, DTLS1_2_VERSION);
        SSL_CTX_set_cipher_list(m->tls_context,
                                "ECDHE-PSK-AES256-CBC-SHA384:PSK-AES256-CBC-SHA384:PSK-AES256-CBC-SHA");
        SSL_CTX_set_psk_server_callback(m->tls_context, server_psk);
        SSL_CTX_set_cookie_generate_cb(m->tls_context, dtls_cookie_generate);
        SSL_CTX_set_cookie_verify_cb(m->tls_context, dtls_cookie_verify);
        m->tls_socket = SSL_new(m->tls_context);

        if (!m->tls_socket) { return NULL; }

        SSL_set_app_data(m->tls_socket, m);
        SSL_set_options(m->tls_socket, SSL_OP_COOKIE_EXCHANGE | SSL_OP_NO_QUERY_MTU);
        SSL_set_mtu(m->tls_socket, 1200);
        BIO *bio = BIO_new_dgram(m->listener, BIO_NOCLOSE);

        if (!bio) { return NULL; }

        SSL_set_bio(m->tls_socket, bio, bio);
        BIO_ADDR *client_addr = BIO_ADDR_new();

        if (!client_addr) { return NULL; }

        for (;;)
        {
            pthread_mutex_lock(&m->lock);
            int stop = m->stop;
            pthread_mutex_unlock(&m->lock);

            if (stop) { BIO_ADDR_free(client_addr); return NULL; }

            int lrc = DTLSv1_listen(m->tls_socket, client_addr);

            if (lrc > 0) { break; }

            if (lrc < 0)
            {
                int err = SSL_get_error(m->tls_socket, lrc);

                if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
                { BIO_ADDR_free(client_addr); return NULL; }
            }

            struct pollfd ready = {m->listener, POLLIN, 0};

            poll(&ready, 1, 50);
        }

        struct sockaddr_in peer = {0};
        size_t addr_len = sizeof(peer.sin_addr);

        if (BIO_ADDR_family(client_addr) == AF_INET
                && BIO_ADDR_rawaddress(client_addr, &peer.sin_addr, &addr_len) == 1)
        {
            peer.sin_family = AF_INET;
            peer.sin_port = BIO_ADDR_rawport(client_addr);
            connect(m->listener, (struct sockaddr *)&peer, sizeof(peer));
            BIO_ctrl_set_connected(bio, &peer);
        }

        BIO_ADDR_free(client_addr);
        pthread_mutex_lock(&m->lock);
        m->client = m->listener;
        ++m->connections;
        pthread_mutex_unlock(&m->lock);

        for (;;)
        {
            pthread_mutex_lock(&m->lock);
            int stop = m->stop;
            pthread_mutex_unlock(&m->lock);

            if (stop) { return NULL; }

            int rc = SSL_accept(m->tls_socket);

            if (rc == 1) { break; }

            int err = SSL_get_error(m->tls_socket, rc);

            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            { return NULL; }

            struct pollfd ready = {m->listener, err == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, 0};

            poll(&ready, 1, 50);

            DTLSv1_handle_timeout(m->tls_socket);
        }

        SSL_set_mtu(m->tls_socket, 4096);
        m->authenticated = 1;

        for (;;)
        {
            pthread_mutex_lock(&m->lock);
            int stop = m->stop;
            pthread_mutex_unlock(&m->lock);

            if (stop) { return NULL; }

            struct pollfd ready = {m->listener, POLLIN, 0};

            int prc = poll(&ready, 1, 50);

            if (prc < 0) { break; }

            if (prc == 0) { continue; }

            pthread_mutex_lock(&m->lock);
            int count = SSL_read(m->tls_socket, input, (int)sizeof(input));

            if (count > 0)
            {
                receive_payload(m, input, (size_t)count);
                stop = m->stop;
                pthread_mutex_unlock(&m->lock);

                if (stop) { break; }

                continue;
            }

            int err = SSL_get_error(m->tls_socket, count);
            pthread_mutex_unlock(&m->lock);

            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) { break; }
        }

        return NULL;
    }

    for (;;)
    {
        pthread_mutex_lock(&m->lock);
        int stop = m->stop;
        pthread_mutex_unlock(&m->lock);

        if (stop) { return NULL; }

        struct pollfd ready = {m->listener, POLLIN, 0};

        int result = poll(&ready, 1, 100);

        if (result < 0) { return NULL; }

        if (result > 0)
        {
            pthread_mutex_lock(&m->lock);
            stop = m->stop;
            pthread_mutex_unlock(&m->lock);

            if (stop || !(ready.revents & POLLIN)) { return NULL; }

            break;
        }
    }

    int fd = accept(m->listener, NULL, NULL);

    if (fd < 0) { return NULL; }

#ifdef SO_NOSIGPIPE
    int suppress_sigpipe = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &suppress_sigpipe,
                   sizeof(suppress_sigpipe)))
    { close(fd); return NULL; }

#endif
    pthread_mutex_lock(&m->lock);
    m->client = fd;

    if (m->receive_window)
    { setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &m->receive_window, sizeof(m->receive_window)); }

    ++m->connections;
    pthread_mutex_unlock(&m->lock);

    if (m->tls)
    {
        if (m->reject_auth == 2)
        { shutdown(fd, SHUT_RDWR); return NULL; }

        m->tls_context = SSL_CTX_new(TLS_server_method());

        if (!m->tls_context) { return NULL; }

        SSL_CTX_set_min_proto_version(m->tls_context, TLS1_2_VERSION);
        SSL_CTX_set_max_proto_version(m->tls_context, TLS1_2_VERSION);
        SSL_CTX_set_cipher_list(m->tls_context, "PSK-AES256-CBC-SHA384");
        SSL_CTX_set_psk_server_callback(m->tls_context, server_psk);
        m->tls_socket = SSL_new(m->tls_context);

        if (!m->tls_socket) { return NULL; }

        SSL_set_app_data(m->tls_socket, m);
        SSL_set_fd(m->tls_socket, fd);

        if (SSL_accept(m->tls_socket) != 1)
        { shutdown(fd, SHUT_RDWR); return NULL; }

        m->authenticated = 1;
    }

    for (;;)
    {
        pthread_mutex_lock(&m->lock);
        hold_reader(m);
        int stall_ms = m->read_stall_ms;
        m->read_stall_ms = 0;

        pthread_mutex_unlock(&m->lock);

        if (stall_ms)
        {
            if (m->receive_window)
            { setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &m->receive_window, sizeof(m->receive_window)); }

            int64_t deadline = test_now_ms() + stall_ms;

            do
            {
                pthread_mutex_lock(&m->lock);
                int stopped = m->stop;

                if (!stopped && audio_samples(m, m->rx_sequence++, 240, 321) == 0)
                { ++m->stall_rx_frames; }

                pthread_mutex_unlock(&m->lock);

                if (stopped) { break; }

                usleep(20000);
            }
            while (test_now_ms() < deadline);

            pthread_mutex_lock(&m->lock);
            m->stall_done = 1;
            pthread_mutex_unlock(&m->lock);
        }

        ssize_t count = m->tls_socket
                        ? SSL_read(m->tls_socket, input + used, (int)(sizeof(input) - used))
                        : recv(fd, input + used, sizeof(input) - used, 0);

        if (count <= 0) { break; }

        used += (size_t)count;
        pthread_mutex_lock(&m->lock);

        if (!m->authenticated)
        {
            if (used < 96) { pthread_mutex_unlock(&m->lock); continue; }

            if (m->reject_auth || memcmp(input, tester_digest, 96))
            { pthread_mutex_unlock(&m->lock); break; }

            m->authenticated = 1;
            memmove(input, input + 96, used - 96);
            used -= 96;
        }

        while (used >= 8)
        {
            size_t n = ((size_t)input[4] << 24) | ((size_t)input[5] << 16)
                       | ((size_t)input[6] << 8) | input[7];

            if (memcmp(input, "\xfe\xfd\xfc\xfb", 4) || n > 4096)
            { ++m->bad; m->stop = 1; break; }

            if (used < n + 12) { break; }

            if (memcmp(input + n + 8, "\xfb\xfc\xfd\xfe", 4))
            { ++m->bad; m->stop = 1; break; }

            receive_payload(m, input + 8, n);
            used -= n + 12;
            memmove(input, input + n + 12, used);
        }

        int stop = m->stop;
        pthread_mutex_unlock(&m->lock);

        if (stop) { break; }
    }

    shutdown(fd, SHUT_RDWR);
    return NULL;
}

static int start_mode(struct radio *m, int udp, int port)
{
    memset(m, 0, sizeof(*m));
    m->client = -1;
    m->sub = 1;
    m->encode_mode = 1;
    m->force_em_reply = -1;
    m->udp = udp;
    m->serial = 12345;
    m->freq_a = m->freq_b = 10136000;
    m->mode[0] = m->mode[1] = 6;
    m->passband[0] = m->passband[1] = 240;
    m->vox_reply = "VXD0";
    strcpy(m->power_reply, "PC030L");
    strcpy(m->mix, "A.B");
    pthread_mutex_init(&m->lock, NULL);
    signal(SIGPIPE, SIG_IGN);
    strcpy(m->password_path, "/tmp/hamlib-k4-test-XXXXXX");
    int secret = mkstemp(m->password_path);

    if (secret < 0) { return -1; }

    int ok = fchmod(secret, 0600) == 0 && write(secret, "tester\n", 7) == 7;
    close(secret);

    if (!ok) { return -1; }

    m->listener = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    socklen_t len = sizeof(addr);

    if (m->listener < 0) { return -1; }

    if (udp)
    {
        int buf = 262144;
        setsockopt(m->listener, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
        setsockopt(m->listener, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));

        if (fcntl(m->listener, F_SETFL, O_NONBLOCK) < 0) { return -1; }
    }

    if (bind(m->listener, (struct sockaddr *)&addr, len))
    {
        int rc = -errno;
        close(m->listener);
        unlink(m->password_path);
        pthread_mutex_destroy(&m->lock);
        return rc;
    }

    if (getsockname(m->listener, (struct sockaddr *)&addr, &len)
            || (!udp && listen(m->listener, 1))) { return -1; }

    m->port = ntohs(addr.sin_port);
    return pthread_create(&m->thread, NULL, serve, m);
}

static int start(struct radio *m)
{
    return start_mode(m, 0, 0);
}

static int start_udp(struct radio *m)
{
    return start_mode(m, 1, 0);
}

static void stop(struct radio *m)
{
    pthread_mutex_lock(&m->lock);
    m->stop = 1;
    m->playout.stop = 1;

    if (m->read_hold) { pthread_cond_signal(&m->read_hold->changed); }

    if (m->client >= 0 && m->client != m->listener) { shutdown(m->client, SHUT_RDWR); }

    shutdown(m->listener, SHUT_RDWR);
    pthread_mutex_unlock(&m->lock);
    pthread_join(m->thread, NULL);

    if (m->playout.started) { pthread_join(m->playout.thread, NULL); }

    if (m->tls_socket) { SSL_free(m->tls_socket); }

    if (m->tls_context) { SSL_CTX_free(m->tls_context); }

    if (m->client >= 0 && m->client != m->listener) { close(m->client); }

    close(m->listener);
    unlink(m->password_path);
    TEST_CHECK(m->bad == 0);
    pthread_mutex_destroy(&m->lock);
}

static int start_pair(struct radio *tcp, struct radio *udp)
{
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        if (start(tcp)) { return -1; }

        int rc = start_mode(udp, 1, tcp->port);

        if (!rc) { return 0; }

        stop(tcp);

        /* TCP and UDP allocate ephemeral ports independently. */
        if (rc != -EADDRINUSE) { return rc; }
    }

    return -EADDRINUSE;
}

static RIG *configure(struct radio *m, const char *receiver)
{
    RIG *rig = rig_init(RIG_MODEL_K4NET);

    if (!rig) { return NULL; }

    char address[64];
    snprintf(address, sizeof(address), "127.0.0.1:%d", m->port);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"),
                            address) == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_tls"),
                            m->tls ? "1" : "0") == RIG_OK);

    if (m->udp)
    {
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_transport"),
                                "udp") == RIG_OK);
    }
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                            m->password_path) == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "net_audio_receiver"),
                            receiver) == RIG_OK);
    return rig;
}

static int open_stream_fmt(RIG *rig, int tx, rig_stream_format_t format,
                           int rate, int channels, size_t bytes,
                           rig_stream_t **stream)
{
    struct rig_stream_config *c = rig_stream_config_alloc();

    if (!c) { return -RIG_ENOMEM; }

    c->type = tx ? RIG_STREAM_TYPE_AUDIO_TX : RIG_STREAM_TYPE_AUDIO_RX;
    c->format = format;
    c->sample_rate = rate;
    c->channels = channels;
    c->buffer_bytes = bytes;
    int ret = rig_stream_open(rig, c, stream);
    rig_stream_config_free(c);
    return ret;
}

static int open_stream(RIG *rig, int tx, int rate, int channels, size_t bytes,
                       rig_stream_t **stream)
{
    return open_stream_fmt(rig, tx, RIG_STREAM_FORMAT_PCM_S16, rate, channels,
                           bytes, stream);
}

static void inject_audio(struct radio *m, int version)
{
    pthread_mutex_lock(&m->lock);
    TEST_CHECK(audio(m, version) == 0);
    pthread_mutex_unlock(&m->lock);
}

static size_t captured(struct radio *m)
{
    pthread_mutex_lock(&m->lock);
    size_t n = m->captured;
    pthread_mutex_unlock(&m->lock);
    return n;
}

static void await_capture(struct radio *m, size_t bytes)
{
    for (int i = 0; i < 300 && captured(m) < bytes; ++i) { usleep(10000); }

    TEST_CHECK(captured(m) == bytes);
    TEST_MSG("captured %zu bytes, expected %zu", captured(m), bytes);
}

static int capture_open_error(enum rig_debug_level_e level, rig_ptr_t opaque,
                              const char *format, va_list arguments)
{
    char *log = opaque;
    (void)level;
    size_t n = strlen(log);
    return vsnprintf(log + n, 2048 - n, format, arguments);
}

static void test_open_prerequisite_diagnostics(void)
{
    const char *reasons[] = {"not configured", "file open failed", "permissions must be 0600",
                             "one nonempty line", "numeric IPv4", "port must be in", "TCP connect"
                            };

    for (size_t scenario = 0; scenario < sizeof(reasons) / sizeof(reasons[0]);
            ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        int refused_socket = -1;

        if (scenario < 2)
        {
            char missing[128];
            snprintf(missing, sizeof(missing), "%s-absent", m.password_path);
            TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                                    scenario ? missing : "") == RIG_OK);
        }
        else if (scenario == 2) { TEST_CHECK(chmod(m.password_path, 0644) == 0); }
        else if (scenario == 3)
        {
            FILE *file = fopen(m.password_path, "w");
            TEST_ASSERT(file != NULL);
            fputs("tester\nsecond-line\n", file);
            fclose(file);
        }
        else if (scenario < 6)
        { TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), scenario == 4 ? "not-an-address" : "127.0.0.1:0") == RIG_OK); }
        else
        {
            refused_socket = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in address = {0};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            socklen_t size = sizeof(address);
            TEST_ASSERT(refused_socket >= 0
                        && bind(refused_socket, (struct sockaddr *)&address, size) == 0);
            TEST_ASSERT(getsockname(refused_socket, (struct sockaddr *)&address,
                                    &size) == 0);
            char endpoint[64];
            snprintf(endpoint, sizeof(endpoint), "127.0.0.1:%u", ntohs(address.sin_port));
            TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"),
                                    endpoint) == RIG_OK);
        }

        char log[2048] = "";
        rig_set_debug(RIG_DEBUG_ERR);
        vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
        int rc = rig_open(rig);
        rig_set_debug_callback(previous, NULL);
        test_debug_init();
        TEST_CHECK(scenario == 6 ? rc == -RIG_EIO
                   || rc == -RIG_ETIMEOUT : rc == -RIG_ECONF);
        TEST_CHECK(strstr(log, reasons[scenario]) != NULL);
        TEST_MSG("diagnostic: %s", log);
        TEST_CHECK(!strstr(log, "tester") && !strstr(log, "second-line")
                   && !strstr(log, m.password_path));

        if (scenario == 6)
        {
            char detail[32];
            snprintf(detail, sizeof(detail), "detail=%d", ECONNREFUSED);
            TEST_CHECK(strstr(log, rc == -RIG_EIO ? detail : "wait failed") != NULL);
            close(refused_socket);
        }

        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.connections == 0 && m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_authentication_failure(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.reject_auth = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_open(rig) < 0);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
}

static void test_tls_psk_session(void)
{
    for (int reject = 0; reject < 3; ++reject)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        m.reject_auth = reject;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        char log[2048] = "";
        rig_set_debug(RIG_DEBUG_ERR);
        vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
        /* An unrelated error on the caller thread must not taint the handshake. */
        ERR_put_error(ERR_LIB_USER, 0, 1, __FILE__, __LINE__);
        int ret = rig_open(rig);
        rig_set_debug_callback(previous, NULL);
        test_debug_init();
        TEST_CHECK(reject ? ret == -RIG_EPROTO : ret == RIG_OK);

        if (reject)
        {
            TEST_CHECK(strstr(log, "TLS PSK handshake:") != NULL);
            TEST_CHECK(strstr(log, "ssl_error=") != NULL);

            if (reject == 1)
            {
                /* Older OpenSSL releases can render TLS alerts as numeric reasons. */
                TEST_CHECK(strstr(log, "alert") || strstr(log, "SSL routines"));
            }
            else
            {
                TEST_CHECK(strstr(log, "EOF") || strstr(log, "eof")
                           || strstr(log, "socket error"));
            }

            TEST_MSG("diagnostic: %s", log);
            TEST_CHECK(!strstr(log, "tester") && !strstr(log, m.password_path));
            TEST_CHECK(!strstr(log, "lib(128)") && !strstr(log, "user lib"));
        }

        if (ret == RIG_OK)
        {
            rig_stream_t *rx = NULL;
            TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
            char reply[32];
            TEST_CHECK(k4_network_transaction(rig, "SM", reply, sizeof(reply)) == RIG_OK);
            int16_t pcm[4];
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                                       NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(pcm) && pcm[0] == -32768 && pcm[2] == 1234);
            rig_stream_close(rig, rx);
            rig_close(rig);
        }

        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_cat_capabilities_and_power_states(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);

    const char *const unavailable[] = {"ifctr", "if_nb", "rx_ant", "essb",
                                       "tx_meter", "fine", "voice", "no_id", NULL};
    for (int i = 0; unavailable[i]; ++i)
    {
        TEST_CHECK(rig_ext_lookup(rig, unavailable[i]) == NULL);
    }
    TEST_CHECK(!rig_has_get_level(rig, RIG_LEVEL_NR));
    TEST_CHECK(!rig_has_set_level(rig, RIG_LEVEL_NR));
    TEST_CHECK(rig->caps->attenuator[0] == 0);
    TEST_CHECK(!rig_has_get_func(rig, RIG_FUNC_SEND_MORSE));
    TEST_CHECK(rig_has_get_func(rig, RIG_FUNC_NB));
    TEST_CHECK(rig->caps->set_trn == NULL);
    TEST_CHECK(rig->caps->get_trn == NULL);
    TEST_CHECK(rig->caps->transceive == RIG_TRN_OFF);
    TEST_CHECK(RIG_IS_CHAN_END(rig->caps->chan_list[0]));
    TEST_CHECK(rig->caps->morse_qsize == 0);
    value_t value = {0};
    int enabled = -1;
    TEST_CHECK(rig_get_level(rig, RIG_VFO_A, RIG_LEVEL_ATT, &value) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_level(rig, RIG_VFO_B, RIG_LEVEL_ATT, value) == -RIG_ENAVAIL);
    TEST_CHECK(rig_get_func(rig, RIG_VFO_A, RIG_FUNC_NB, &enabled) == RIG_OK && enabled == 0);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_NB, 1) == RIG_OK);
    TEST_CHECK(rig_get_func(rig, RIG_VFO_B, RIG_FUNC_NB, &enabled) == RIG_OK && enabled == 1);
    TEST_CHECK(rig_get_func(rig, RIG_VFO_A, RIG_FUNC_NB, &enabled) == RIG_OK && enabled == 0);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_A, RIG_FUNC_VOX, 1) == -RIG_ENAVAIL);
    TEST_CHECK(rig_get_ext_level(rig, RIG_VFO_CURR, TOK_TX_METER, &value) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_ext_parm(rig, TOK_NO_ID, value) == -RIG_ENAVAIL);
    TEST_CHECK(!(rig->caps->tx_range_list1[0].ant & RIG_ANT_4));
    TEST_CHECK(rig_set_ant(rig, RIG_VFO_CURR, RIG_ANT_4, value) == -RIG_ENAVAIL);

    shortfreq_t offset;
    TEST_CHECK(rig_set_rit(rig, RIG_VFO_CURR, 1234) == RIG_OK);
    TEST_CHECK(rig_get_rit(rig, RIG_VFO_CURR, &offset) == RIG_OK && offset == 1234);
    TEST_CHECK(rig_set_xit(rig, RIG_VFO_CURR, -12) == RIG_OK);
    TEST_CHECK(rig_get_xit(rig, RIG_VFO_CURR, &offset) == RIG_OK && offset == -12);
    TEST_CHECK(rig_set_rit(rig, RIG_VFO_CURR, 0) == RIG_OK);
    TEST_CHECK(rig_get_rit(rig, RIG_VFO_CURR, &offset) == RIG_OK && offset == 0);

    hamlib_token_t link = rig_ext_token_lookup(rig, "link_vfos");
    TEST_ASSERT(link != RIG_CONF_END);
    value.i = 1;
    TEST_CHECK(rig_set_ext_level(rig, RIG_VFO_CURR, link, value) == RIG_OK);
    value.i = 0;
    TEST_CHECK(rig_get_ext_level(rig, RIG_VFO_CURR, link, &value) == RIG_OK && value.i == 1);

    TEST_CHECK(rig_set_powerstat(rig, RIG_POWER_ON) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_powerstat(rig, RIG_POWER_STANDBY) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_powerstat(rig, RIG_POWER_OPERATE) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_powerstat(rig, RIG_POWER_UNKNOWN) == -RIG_ENAVAIL);
    TEST_CHECK(k4_network_transaction(rig, "PS8", NULL, 0) == -RIG_ECONF);
    TEST_CHECK(k4_network_transaction(rig, "PS88", NULL, 0) == -RIG_ECONF);
    TEST_CHECK(rig_set_powerstat(rig, RIG_POWER_OFF) == RIG_OK);
    char reply[16];
    TEST_CHECK(k4_network_query_fresh(rig, "PS", reply, sizeof(reply)) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.power_offs == 1 && m.keys == 0);
    TEST_CHECK(m.noise_blanker[0] == 0 && m.noise_blanker[1] == 1);
}

static void test_native_gain_controls(void)
{
    static const struct
    {
        setting_t level;
        const char *set, *reply;
    } controls[] =
    {
        {RIG_LEVEL_AF, "AG015", "AG045"},
        {RIG_LEVEL_RF, "RG-45", "RG-15"},
        {RIG_LEVEL_MICGAIN, "MG020", "MG060"},
        {RIG_LEVEL_SQL, "SQ010", "SQ030"},
        {RIG_LEVEL_COMP, "CP008", "CP022"}
    };
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);

    for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i)
    {
        pthread_mutex_lock(&m.lock);
        strcpy(m.expected_gain_set, controls[i].set);
        strcpy(m.gain_reply, controls[i].reply);
        pthread_mutex_unlock(&m.lock);
        value_t value = {.f = 0.25f};
        TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, controls[i].level, value) == RIG_OK);
        TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, controls[i].level, &value) == RIG_OK);
        TEST_CHECK(value.f == (controls[i].level == RIG_LEVEL_COMP ? 22.0f / 30.0f : 0.75f));
    }

    pthread_mutex_lock(&m.lock);
    strcpy(m.gain_reply, "RG+15");
    pthread_mutex_unlock(&m.lock);
    value_t value = {0};
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RF, &value) == -RIG_EPROTO);

    pthread_mutex_lock(&m.lock);
    strcpy(m.gain_reply, "GT0021");
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_AGC, &value) == RIG_OK
               && value.i == RIG_AGC_FAST);
    pthread_mutex_lock(&m.lock);
    strcpy(m.gain_reply, "GT0040");
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_AGC, &value) == RIG_OK
               && value.i == RIG_AGC_OFF);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.gain_sets == 5);
}

static void test_receiver_gains_and_mute(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.receiver_gain[0][0] = 42;
    m.receiver_gain[1][0] = 18;
    m.receiver_gain[0][1] = 12;
    m.receiver_gain[1][1] = 24;
    m.receiver_gain[0][2] = 8;
    m.receiver_gain[1][2] = 12;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    const setting_t levels[] = {RIG_LEVEL_AF, RIG_LEVEL_RF, RIG_LEVEL_SQL};
    const float main[] = {0.7f, 0.8f, 0.2f}, sub[] = {0.3f, 0.6f, 0.3f};

    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i)
    {
        value_t value;
        TEST_CHECK(rig_get_level(rig, RIG_VFO_MAIN, levels[i], &value) == RIG_OK
                   && value.f == main[i]);
        TEST_CHECK(rig_get_level(rig, RIG_VFO_SUB, levels[i], &value) == RIG_OK
                   && value.f == sub[i]);
        value.f = 0.5f;
        TEST_CHECK(rig_set_level(rig, RIG_VFO_B, levels[i], value) == RIG_OK);
        TEST_CHECK(rig_get_level(rig, RIG_VFO_B, levels[i], &value) == RIG_OK
                   && value.f == 0.5f);
        TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, levels[i], &value) == RIG_OK
                   && value.f == main[i]);
    }

    TEST_CHECK(rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 0) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 1) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 1) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 0) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 0) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.mute_changes[1] == 3); /* Includes the initial gain set. */
    TEST_CHECK(m.receiver_gain[0][0] == 42 && m.receiver_gain[1][0] == 30);
    m.lose_restore_reply = 1;
    pthread_mutex_unlock(&m.lock);

    TEST_CHECK(rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_MUTE, 1) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_MUTE, 0) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_MUTE, 0) == -RIG_ETIMEOUT);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.mute_changes[0] == 0 && m.mute_changes[1] == 5);
    TEST_CHECK(m.receiver_gain[1][0] == 30);
}

static void test_stream_configuration_bounds_and_opt_in(void)
{
    const int values[] = {-1, 0, 7};

    for (size_t scenario = 0; scenario < sizeof(values) / sizeof(values[0]);
            ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        hamlib_token_t token = rig_token_lookup(rig, "k4_stream_latency");
        TEST_CHECK(rig_set_conf(rig, token, "-2") == -RIG_EINVAL);
        TEST_CHECK(rig_set_conf(rig, token, "8") == -RIG_EINVAL);
        TEST_CHECK(rig_set_conf(rig, token, "7junk") == -RIG_EINVAL);
        char value[16];
        hamlib_token_t record = rig_token_lookup(rig, "k4_tx_record_ms");
        TEST_CHECK(rig_get_conf2(rig, record, value, sizeof(value)) == RIG_OK
                   && !strcmp(value, "5000"));
        TEST_CHECK(rig_set_conf(rig, record, "1999") == -RIG_EINVAL);
        TEST_CHECK(rig_set_conf(rig, record, "10001") == -RIG_EINVAL);
        TEST_CHECK(rig_set_conf(rig, record, "2000") == RIG_OK);
        TEST_CHECK(rig_get_conf2(rig, record, value, sizeof(value)) == RIG_OK
                   && !strcmp(value, "2000"));
        TEST_CHECK(rig_set_conf(rig, record, "10000") == RIG_OK);
        TEST_CHECK(rig_get_conf2(rig, record, value, sizeof(value)) == RIG_OK
                   && !strcmp(value, "10000"));
        TEST_CHECK(rig_set_conf(rig, record, "5000") == RIG_OK);

        if (values[scenario] >= 0)
        {
            snprintf(value, sizeof(value), "%d", values[scenario]);
            TEST_CHECK(rig_set_conf(rig, token, value) == RIG_OK);
        }

        TEST_CHECK(rig_get_conf2(rig, token, value, sizeof(value)) == RIG_OK);
        TEST_CHECK(atoi(value) == values[scenario]);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(m.latency_commands == (values[scenario] >= 0));

        if (values[scenario] >= 0) { TEST_CHECK(m.latency_value == values[scenario]); }

        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

#ifdef HAVE_K4_OPUS
enum { OPUS_BURST_PACKETS = 4, OPUS_BURST_TAIL = 120 };

static int write_opus_continuous_burst(RIG *rig, rig_stream_t *tx);
static void await_opus_packets(struct radio *m, int expected_packets);
static void check_opus_burst_tail(const struct radio *m);
#endif

static void test_netrigctl_cat_and_audio_mode(int opus)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    int port = find_free_port();
    char radio_address[64], daemon_address[64], port_arg[16], config[160];
    snprintf(radio_address, sizeof(radio_address), "127.0.0.1:%d", m.port);
    snprintf(daemon_address, sizeof(daemon_address), "127.0.0.1:%d", port);
    snprintf(port_arg, sizeof(port_arg), "%d", port);
    snprintf(config, sizeof(config), "k4_password_file=%s%s", m.password_path,
             opus ? ",k4_audio_format=em2,net_tx_lead_ms=100" : "");
    char model[16];
    snprintf(model, sizeof(model), "%d", (int)RIG_MODEL_K4NET);
    char *args[] = {"rigctld", "-m", model, "-r", radio_address, "-C", config,
                    "-T", "127.0.0.1", "-t", port_arg,
                    getenv("RIG_TEST_DEBUG") ? "-vvvvv" : "-vvv", NULL};
    pid_t pid;
    RIG *rig = NULL;
    rig_stream_t *rx = NULL, *tx = NULL;
    int spawned = 0, opened = 0, keyed = 0;
    extern char **environ;

    posix_spawn_file_actions_t actions;
    if (!TEST_CHECK(port > 0)
            || !TEST_CHECK(posix_spawn_file_actions_init(&actions) == 0))
    {
        goto done;
    }
    int rc = posix_spawn_file_actions_addclose(&actions, m.listener);
    if (rc == 0)
    {
        rc = posix_spawnp(&pid, find_rigctld(), &actions, NULL, args, environ);
    }
    posix_spawn_file_actions_destroy(&actions);
    if (!TEST_CHECK(rc == 0)) { goto done; }
    spawned = 1;
    if (!TEST_CHECK(wait_for_rigctld(port, 5000) == 0)) { goto done; }

    rig = rig_init(RIG_MODEL_NETRIGCTL);
    if (!TEST_CHECK(rig != NULL)
            || !TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"),
                                        daemon_address) == RIG_OK)
            || !TEST_CHECK(rig_open(rig) == RIG_OK))
    {
        goto done;
    }
    opened = 1;
    freq_t freq = 0;
    if (!TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK)
            || !TEST_CHECK(freq == m.freq_a))
    {
        goto done;
    }

    size_t count = 0;
    if (!opus)
    {
        if (!TEST_CHECK(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK))
        {
            goto done;
        }

        const int16_t expected[] = {17319, 17319, 17319, 17319};
        int16_t received[4] = {0};
        pthread_mutex_lock(&m.lock);
        int sent = audio_samples(&m, m.rx_sequence++, 4, expected[0]);
        pthread_mutex_unlock(&m.lock);
        if (!TEST_CHECK(sent == 0)) { goto done; }
        if (!TEST_CHECK(rig_stream_read(rig, rx, received, sizeof(received),
                                        &count, 5000, NULL) == RIG_OK)
                || !TEST_CHECK(count == sizeof(expected)
                               && memcmp(received, expected, sizeof(expected)) == 0))
        {
            goto done;
        }
        TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        rx = NULL;
    }

    if (!TEST_CHECK(open_stream(rig, 1, 12000, 2, 0, &tx) == RIG_OK)
            || !TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK))
    {
        goto done;
    }
    keyed = 1;

#ifdef HAVE_K4_OPUS
    if (opus)
    {
        if (!write_opus_continuous_burst(rig, tx)) { goto done; }

        /* The UDP EOB alone must make the last partial frame ready. */
        await_opus_packets(&m, OPUS_BURST_PACKETS);
        TEST_CHECK(rig_stream_drain(rig, tx, 3000) == RIG_OK);
        goto done;
    }
#endif

    int16_t pcm[240 * 2];
    unsigned char wire[sizeof(pcm)];
    for (size_t i = 0; i < sizeof(pcm) / sizeof(pcm[0]); ++i)
    {
        pcm[i] = (int16_t)((int)i * 43 - 12000);
        wire[2 * i] = (unsigned char)pcm[i];
        wire[2 * i + 1] = (unsigned char)((uint16_t)pcm[i] >> 8);
    }
    count = 0;
    if (!TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &count,
                                     1000, NULL) == RIG_OK)
            || !TEST_CHECK(count == sizeof(pcm)))
    {
        goto done;
    }
    /* The TCP drain can overtake the UDP audio. Wait for receipt at the
     * radio before checking the drain and issuing PTT OFF. */
    await_capture(&m, sizeof(pcm));
    TEST_CHECK(rig_stream_drain(rig, tx, 3000) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(memcmp(m.capture, wire, sizeof(wire)) == 0);
    pthread_mutex_unlock(&m.lock);

done:
    if (keyed) { TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK); }
    if (tx) { TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK); }
    if (rx) { TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK); }
    if (opened) { rig_close(rig); }
    if (rig) { rig_cleanup(rig); }
    if (spawned)
    {
        int status;
        TEST_CHECK(kill(pid, SIGTERM) == 0);
        TEST_CHECK(waitpid(pid, &status, 0) == pid
                   && ((WIFEXITED(status) && WEXITSTATUS(status) == 0)
                       || (WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM)));
    }
    stop(&m);
    TEST_CHECK(m.authenticated && m.connections == 1 && m.fa_queries > 0);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.audio_after_unkey == 0);

#ifdef HAVE_K4_OPUS
    if (opus) { check_opus_burst_tail(&m); }
#endif
}

static void test_netrigctl_cat_and_audio(void)
{
    test_netrigctl_cat_and_audio_mode(0);
}

#ifdef HAVE_K4_OPUS
static void test_netrigctl_opus_partial_final_burst(void)
{
    test_netrigctl_cat_and_audio_mode(1);
}
#endif

static void test_receiver_selection_and_fragmented_cat(void)
{
    const int16_t expected[2][4] = {{-32768, -1, 1234, 0}, {32767, 1, -1234, -1}};

    for (int receiver = 0; receiver < 2; ++receiver)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.fragmented = 1;
        RIG *rig = configure(&m, receiver ? "Sub" : "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        TEST_CHECK(rig_stream_caps_count(rig) == 2);
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        freq_t frequency = 0;
        TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK);
        TEST_CHECK(frequency == 10136000);

        for (int version = 0; version < 2; ++version)
        {
            inject_audio(&m, version);
            int16_t pcm[4] = {0};
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                                       NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(pcm));
            TEST_CHECK(memcmp(pcm, expected[receiver], sizeof(pcm)) == 0);
        }

        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0 && m.connections == 1);
    }
}

static void test_rx_sequence_gaps(void)
{
    for (int scenario = 0; scenario < 5; ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        unsigned first = scenario == 1 ? 255 : 10;
        unsigned second = scenario == 1 ? 0 : scenario == 3 ? 200 : 12;
        unsigned second_count = scenario == 2 ? 5 : 4;
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(audio_samples(&m, first, 4, 1000) == 0);
        pthread_mutex_unlock(&m.lock);
        int16_t pcm[16] = {0};
        size_t got = 0;
        TEST_CHECK(rig_stream_read(rig, rx, pcm, 8, &got, 1000, NULL) == RIG_OK
                   && got == 8);
        TEST_CHECK(pcm[0] == 1000);

        if (scenario == 4) { usleep(120000); }

        pthread_mutex_lock(&m.lock);
        TEST_CHECK(audio_samples(&m, second, second_count, 2000) == 0);
        pthread_mutex_unlock(&m.lock);
        size_t expected_samples = second_count + (scenario == 0 ? 4 : 0);
        got = 0;
        size_t total = 0;

        while (total < expected_samples * 2)
        {
            size_t n = 0;
            int rc = rig_stream_read(rig, rx, (unsigned char *)pcm + total,
                                     expected_samples * 2 - total, &n, 1000, NULL);
            TEST_CHECK(rc == RIG_OK && n > 0);

            if (rc != RIG_OK || !n) { break; }

            total += n;
        }

        TEST_CHECK(total == expected_samples * 2);

        for (size_t i = 0; i < expected_samples; ++i)
        { TEST_CHECK(pcm[i] == (scenario == 0 && i < 4 ? 0 : 2000)); }

        struct rig_stream_stats stats;

        TEST_ASSERT(rig_stream_get_stats(rig, rx, &stats) == RIG_OK);
        TEST_CHECK(stats.gaps == (scenario == 1 ? 0 : 1));
        TEST_CHECK(stats.gaps_unknown == (scenario >= 2 ? 1 : 0));
        TEST_CHECK(stats.concealed_samples_gap == (scenario == 0 ? 4 : 0));
        TEST_CHECK(stats.overruns == 0);
        struct rig_stream_time_anchor time_anchor;
        TEST_CHECK(rig_stream_get_time_anchor(rx, &time_anchor) == RIG_OK);
        TEST_CHECK(time_anchor.source == RIG_STREAM_TIME_SRC_HOST);

        if (scenario != 1)
        { TEST_CHECK(time_anchor.flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY); }

        rig_stream_close(rig, rx); rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_rx_burst_after_stall(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    usleep(250000);
    pthread_mutex_lock(&m.lock);

    for (unsigned i = 0; i < 150; ++i)
    { TEST_CHECK(audio_samples(&m, i, 240, (int16_t)(1000 + i)) == 0); }

    pthread_mutex_unlock(&m.lock);
    /* Let the full three-second burst accumulate before consuming it. */
    int64_t deadline = test_now_ms() + 2000;

    while (rig_stream_get_samples_written(rx) < 36000 && test_now_ms() < deadline)
    { usleep(1000); }

    TEST_CHECK(rig_stream_get_samples_written(rx) == 36000);

    for (unsigned i = 0; i < 150; ++i)
    {
        int16_t pcm[240];
        size_t total = 0;

        while (total < sizeof(pcm))
        {
            size_t got = 0;
            int rc = rig_stream_read(rig, rx, (unsigned char *)pcm + total,
                                     sizeof(pcm) - total, &got, 1000, NULL);
            TEST_CHECK(rc == RIG_OK && got > 0);

            if (rc != RIG_OK || !got) { break; }

            total += got;
        }

        TEST_CHECK(total == sizeof(pcm));

        for (size_t j = 0; j < total / 2; ++j) { TEST_CHECK(pcm[j] == 1000 + (int)i); }
    }

    struct rig_stream_stats stats;

    TEST_ASSERT(rig_stream_get_stats(rig, rx, &stats) == RIG_OK);
    TEST_CHECK(stats.overruns == 0 && stats.gaps == 0);
    rig_stream_close(rig, rx); rig_close(rig); rig_cleanup(rig); stop(&m);
}

static void test_rx_routing_does_not_gate_tx(void)
{
    for (int disabled_sub = 0; disabled_sub < 2; ++disabled_sub)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);

        if (disabled_sub) { m.sub = 0; }
        else { strcpy(m.mix, "AB.AB"); }

        RIG *rig = configure(&m, disabled_sub ? "Sub" : "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *stream = NULL;
        TEST_CHECK(open_stream(rig, 0, 12000, 1, 0, &stream) == -RIG_ECONF);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 0, &stream) == RIG_OK);
        int16_t pcm[2] = {1000, 1000};
        size_t wrote = 99;
        TEST_CHECK(rig_stream_write(rig, stream, pcm, sizeof(pcm), &wrote, 0,
                                    NULL) < 0);
        TEST_CHECK(wrote == 0);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_serial_mismatch_precedes_setup(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_serial"),
                            "54321") == RIG_OK);
    TEST_CHECK(rig_open(rig) == -RIG_ECONF);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.settings == 0 && m.keys == 0 && m.audio_frames == 0);
}

static void test_unsolicited_routing_change_invalidates_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    const char *unsafe[] = {"TX", "FA00010136000;TX", "RX", "SWH16", "TS1",
                            "TM1", "BY1", "UP1", "DN1", "VX1", "TM;TX", "KY E", NULL
                           };

    for (size_t i = 0; unsafe[i]; ++i)
    {
        TEST_CHECK(k4_network_transaction(rig, unsafe[i], NULL, 0) == -RIG_ECONF);
    }

    pthread_mutex_lock(&m.lock);
    TEST_CHECK(cat(&m, "MXAB.AB;") == 0);
    TEST_CHECK(audio(&m, 1) == 0);
    pthread_mutex_unlock(&m.lock);
    int16_t pcm[4];
    size_t got = 0;
    int ret = rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000, NULL);
    TEST_CHECK(ret < 0 && ret != -RIG_ETIMEOUT && got == 0);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
}

static void test_fresh_query_fences_older_response(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 1000) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.stale_power = 1;
    TEST_CHECK(cat(&m, "PC001;") == 0);
    pthread_mutex_unlock(&m.lock);
    char reply[32];
    TEST_CHECK(k4_network_transaction(rig, "PCX", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "PC030L"));
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(!m.stale_power && m.keys == 0 && m.audio_frames == 0);
}

static void test_retained_query_observes_rollback(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.freq_a = 14074000;
    m.rollback_frequency = 10136000;
    m.rollback_on_fa = 1;
    pthread_mutex_unlock(&m.lock);
    char reply[32];
    TEST_CHECK(k4_network_query_retained(rig, "FA", reply,
                                         sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
}

static int stall_setter_reply_window(enum rig_debug_level_e level,
                                     rig_ptr_t opaque,
                                     const char *format, va_list arguments)
{
    int *stalled = opaque;
    char text[512];
    (void)level;
    int count = vsnprintf(text, sizeof(text), format, arguments);

    if (strstr(text, " SEND FA00014074000;"))
    {
        ++*stalled;
        /* The worker must ingest ER before the caller starts verification. */
        usleep(50000);
    }

    return count;
}

static void test_network_setters_verify_retained_state(void)
{
    for (int rollback = 0; rollback < 3; ++rollback)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "timeout"),
                                "300") == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.freq_b = 14075000;
        m.split = 1;
        m.reject_frequency_set = rollback == 0 ? 1 : rollback == 2 ? 2 : 0;
        m.rollback_on_set = rollback == 1;
        pthread_mutex_unlock(&m.lock);
        int stalled = 0;
        vprintf_cb_t previous = NULL;

        if (rollback == 2)
        {
            rig_set_debug(RIG_DEBUG_VERBOSE);
            previous = rig_set_debug_callback(stall_setter_reply_window, &stalled);
        }

        TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14074000) == -RIG_ERJCTED);

        if (rollback == 2)
        {
            rig_set_debug_callback(previous, NULL);
            test_debug_init();
            TEST_CHECK(stalled == 1);
        }

        freq_t frequency = 0;
        TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
                   && frequency == (rollback == 2 ? 14074000 : 10136000));
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(m.fa_sets == 1 && m.freq_b == 14075000);
        m.reject_frequency_set = 0;
        pthread_mutex_unlock(&m.lock);
        freq_t accepted = rollback == 2 ? 14076000 : 14074000;
        TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, accepted) == RIG_OK);
        TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
                   && frequency == accepted);
        TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF,
                                     RIG_VFO_A) == RIG_OK);
        split_t split = RIG_SPLIT_ON;
        vfo_t tx = RIG_VFO_NONE;
        TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
        TEST_CHECK(split == RIG_SPLIT_OFF && tx == RIG_VFO_A);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(m.fa_sets == 2 && m.freq_b == 14075000 && m.fb_sets == 0
                   && m.fr_sets == 0);
        pthread_mutex_unlock(&m.lock);
        rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_network_confirmation_window(void)
{
    for (int scenario = 0; scenario < 3; ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "timeout"),
                                 "400") == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.freq_b = 14075000;
        m.rollback_on_set = scenario != 0;
        if (scenario == 2) { m.omit_fa_readback = 3; }
        else { m.delay_fa_readback = 2; }
        pthread_mutex_unlock(&m.lock);

        char reply[32];
        alarm(8);
        int result = rig_set_freq(rig, RIG_VFO_A, 14074000);
        int next = k4_network_query_fresh(rig, "FB", reply, sizeof(reply));
        if (scenario == 2)
        {
            /* Two old values do not override loss of the outstanding reply. */
            TEST_CHECK(result == -RIG_ETIMEOUT && next == -RIG_ETIMEOUT);
        }
        else
        {
            TEST_CHECK(result == (scenario ? -RIG_ERJCTED : RIG_OK));
            TEST_CHECK(next == RIG_OK && !strcmp(reply, "FB00014075000"));
            TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14076000) == RIG_OK);
        }
        alarm(0);
        rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(!m.delay_fa_readback && !m.omit_fa_readback);
        TEST_CHECK(m.fa_sets == (scenario == 2 ? 1 : 2));
        TEST_CHECK(m.freq_a == (scenario == 2 ? 10136000 : 14076000));
    }
}

static void test_cat_rejection_correlation(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 1000) == RIG_OK);
    char reply[32];

    for (int kind = 1; kind <= 4; ++kind)
    {
        pthread_mutex_lock(&m.lock);
        m.query_rejection = kind;
        pthread_mutex_unlock(&m.lock);
        char log[2048] = "";
        rig_set_debug(RIG_DEBUG_ERR);
        vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
        TEST_CHECK(k4_network_transaction(rig, "FA;", reply,
                                          sizeof(reply)) == (kind < 3 ? -RIG_ERJCTED : RIG_OK));
        rig_set_debug_callback(previous, NULL);
        test_debug_init();

        if (kind == 4)
        {
            TEST_CHECK(strstr(log, "asynchronous radio error ER01") != NULL);
            TEST_CHECK(strstr(log, "asynchronous radio error ER04") != NULL);
            TEST_CHECK(strstr(log, "RX/TX low-pass filter") != NULL);
            TEST_CHECK(strstr(log, "not correlated to a command") != NULL);
            TEST_CHECK(strstr(log, "ER04: VFO B too high?") != NULL);
            TEST_CHECK(strstr(log, "ER99: Diagnostic detail") != NULL);
        }

        TEST_CHECK(k4_network_transaction(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(!strcmp(reply, "FA00010136000"));
    }

    pthread_mutex_lock(&m.lock);
    m.stale_rejection = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(!m.stale_rejection && m.keys == 0 && m.audio_frames == 0);
}

static void test_cat_timeouts_preserve_reply_correlation(void)
{
    for (int scenario = 0; scenario < 3; ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.silent_query = scenario == 2 ? 2 : scenario == 0;
        m.hold_pong = scenario == 1;
        pthread_mutex_unlock(&m.lock);
        struct timespec start_time, end_time;
        char reply[32];
        clock_gettime(CLOCK_MONOTONIC, &start_time);
        char log[2048] = "";
        rig_set_debug(RIG_DEBUG_ERR);
        vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
        alarm(6);
        TEST_CHECK(k4_network_query_fresh(rig,
                                          scenario == 2 ? "SNredactionmarker" : "FA", reply,
                                          sizeof(reply)) == -RIG_ETIMEOUT);
        alarm(0);
        rig_set_debug_callback(previous, NULL);
        test_debug_init();

        if (scenario == 1)
        {
            TEST_CHECK(strstr(log, "CAT not submitted:") != NULL);
            TEST_CHECK(strstr(log, "stall_ms=") != NULL);
        }
        else
        {
            TEST_CHECK(strstr(log, scenario == 2 ? "command=<redacted>" : "command=FA") !=
                       NULL);
            TEST_CHECK(strstr(log, "phase=reply sent=1 barrier=3 pings=0") != NULL);
            TEST_CHECK(strstr(log, "receive_age_ms=") != NULL);
        }

        TEST_CHECK(strstr(log, "redactionmarker") == NULL);
        clock_gettime(CLOCK_MONOTONIC, &end_time);
        double elapsed = end_time.tv_sec - start_time.tv_sec + (end_time.tv_nsec -
            start_time.tv_nsec) / 1e9;
        TEST_CHECK(elapsed >= 1.8 && elapsed < 4.5);

        if (scenario == 1)
        {
            pthread_mutex_lock(&m.lock);
            m.hold_pong = 0;
            TEST_CHECK(m.held_pongs > 0);

            while (m.held_pongs > 0)
            {
                TEST_CHECK(cat(&m, "PONG;") == 0);
                --m.held_pongs;
            }

            pthread_mutex_unlock(&m.lock);
            TEST_CHECK(k4_network_query_fresh(rig, "SN", reply, sizeof(reply)) == RIG_OK);
            TEST_CHECK(!strcmp(reply, "SN12345"));
        }
        else { TEST_CHECK(k4_network_query_fresh(rig, "SN", reply, sizeof(reply)) == -RIG_ETIMEOUT); }

        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_missing_pong_with_live_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);

    pthread_mutex_lock(&m.lock);
    m.hold_pong = 1;
    pthread_mutex_unlock(&m.lock);
    int rc = RIG_OK, held = 0, sent = 0;
    int64_t held_at = 0, last_live = 0;
    int64_t deadline = test_now_ms() + 9000;

    do
    {
        pthread_mutex_lock(&m.lock);
        held = m.held_pongs;

        if (held && !held_at) { held_at = test_now_ms(); }

        /* A buffered early frame cannot prove RX is still live near expiry. */
        int late = held_at && test_now_ms() - held_at >= 4000;

        if (!sent) { sent = audio_samples(&m, m.rx_sequence++, 240, late ? 322 : 321); }

        pthread_mutex_unlock(&m.lock);
        int16_t samples[240];
        size_t count = 0;
        rc = rig_stream_read(rig, rx, samples, sizeof(samples), &count, 40, NULL);

        /* Previously buffered PCM remains readable after socket shutdown. */
        if (rc == RIG_OK)
        {
            TEST_CHECK(count == sizeof(samples) && (samples[0] == 321 || samples[0] == 322));

            if (count == sizeof(samples) && samples[0] == 322) { last_live = test_now_ms(); }
        }

        if (rc != RIG_OK && rc != -RIG_ETIMEOUT) { break; }

        if (!sent) { usleep(20000); }
    }
    while (test_now_ms() < deadline);

    TEST_CHECK(rc == -RIG_EIO);
    TEST_MSG("read=%d send=%d held=%d", rc, sent, held);
    TEST_CHECK(held == 1);
    TEST_CHECK(last_live != 0);
    TEST_MSG("no late RX marker after withheld PONG (read=%d send=%d held=%d)", rc, sent, held);
    freq_t freq = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == -RIG_ETIMEOUT);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_large_state_dump_preserves_routing(void)
{
    for (int sub = 0; sub < 2; ++sub)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.route_dump = 1;
        m.fragmented = 1;
        RIG *rig = configure(&m, sub ? "Sub" : "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL;
        int rc = open_stream(rig, 0, 12000, 1, 0, &rx);
        TEST_CHECK(rc == RIG_OK);

        if (rc == RIG_OK)
        {
            inject_audio(&m, 1);
            int16_t pcm[4];
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                                       NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(pcm) && pcm[0] == (sub ? 32767 : -32768));
            rig_stream_close(rig, rx);
        }

        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_explicit_route_query_supersedes_startup_report(void)
{
    static const struct
    {
        int report, enabled;
        const char *receiver;
    } cases[] =
    {
        {1, 1, "Main"}, {1, 1, "Sub"}, {3, 1, "Main"}, {3, 1, "Sub"},
        {0, 0, "Main"}, {2, -1, "Main"}
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.startup_sub3 = 1;
        m.sub = cases[i].report;
        RIG *rig = configure(&m, cases[i].receiver);
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL;
        int rc = open_stream(rig, 0, 12000, 1, 0, &rx);
        TEST_CHECK(rc == (cases[i].enabled < 0 ? -RIG_ECONF : RIG_OK));
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(m.sub_queries == 1);
        TEST_CHECK(m.mix_queries == (cases[i].enabled == 1));
        TEST_CHECK(m.effects_queries == (cases[i].enabled == 0));
        pthread_mutex_unlock(&m.lock);

        int status = -1;
        rc = rig_get_func(rig, RIG_VFO_CURR, RIG_FUNC_DUAL_WATCH, &status);
        TEST_CHECK(rc == (cases[i].enabled < 0 ? -RIG_EPROTO : RIG_OK));

        if (rc == RIG_OK) { TEST_CHECK(status == cases[i].enabled); }

        if (rx && cases[i].enabled == 1)
        {
            const int16_t main[] = {INT16_MIN, -1, 1234, 0};
            const int16_t sub[] = {INT16_MAX, 1, -1234, -1};
            const int16_t *expected = !strcmp(cases[i].receiver, "Sub") ? sub : main;
            int16_t pcm[4] = {0};
            size_t got = 0;

            pthread_mutex_lock(&m.lock);
            TEST_CHECK(cat(&m, cases[i].report == 1 ? "SB3;" : "SB1;") == 0);
            TEST_CHECK(audio(&m, 1) == 0);
            pthread_mutex_unlock(&m.lock);
            TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 2000,
                                       NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(pcm) && !memcmp(pcm, expected, sizeof(pcm)));

            pthread_mutex_lock(&m.lock);
            TEST_CHECK(cat(&m, cases[i].report == 1 ? "SB0;" : "SB2;") == 0);
            TEST_CHECK(audio(&m, 1) == 0);
            pthread_mutex_unlock(&m.lock);
            TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 2000,
                                       NULL) == -RIG_EIO && got == 0);
        }

        if (rx) { rig_stream_close(rig, rx); }

        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_public_getters_bypass_network_cache(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 10000) == RIG_OK);
    freq_t frequency = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
               && frequency == 10136000);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == 10136000);
    pthread_mutex_lock(&m.lock);
    m.freq_a = 14074000; m.freq_b = 14075000; m.split = 1; m.stale_frequency = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
               && frequency == 14074000);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == 14075000);
    vfo_t vfo, tx;
    split_t split;
    TEST_CHECK(rig_get_vfo(rig, &vfo) == RIG_OK && vfo == RIG_VFO_A);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
    TEST_CHECK(split == RIG_SPLIT_ON && tx == RIG_VFO_B);
    pthread_mutex_lock(&m.lock);
    m.query_rejection = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == -RIG_ERJCTED);
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.fa_queries >= 3 && m.fb_queries >= 2 && m.ft_queries
               && m.if_queries == 0);
}

struct if_peer_state
{
    int queries, split, ft_queries, ft_sets, readbacks, unexpected;
};

struct if_peer
{
    int fd;
    pthread_mutex_t lock;
    struct if_peer_state state;
};

static struct if_peer_state if_peer_snapshot(struct if_peer *peer)
{
    pthread_mutex_lock(&peer->lock);
    struct if_peer_state state = peer->state;
    pthread_mutex_unlock(&peer->lock);
    return state;
}

static void *serve_if(void *opaque)
{
    struct if_peer *peer = opaque;
    struct if_peer_state *state = &peer->state;
    char command[8];
    size_t used = 0;

    while (recv(peer->fd, command + used, 1, 0) == 1)
    {
        if (command[used++] != ';') { if (used == sizeof(command)) { break; } continue; }

        char reply[64] = "";
        pthread_mutex_lock(&peer->lock);

        if (used == 3 && !memcmp(command, "IF;", 3))
        {
            ++state->queries;

            if (state->queries > 2) { strcpy(reply, "?;"); }
            else { if_reply(reply, state->queries == 2); }
        }
        else if (used == 3 && !memcmp(command, "FT;", 3))
        {
            ++state->ft_queries;
            ++state->readbacks;
            snprintf(reply, sizeof(reply), "FT%d;", state->split);
        }
        else if (used == 4 && (!memcmp(command, "FT0;", 4)
                               || !memcmp(command, "FT1;", 4)))
        {
            ++state->ft_sets;
            state->split = command[2] == '1';
            state->readbacks = 0;
        }
        else if (used == 3 && !memcmp(command, "ID;", 3))
        { strcpy(reply, "ID017;"); }
        else { ++state->unexpected; }

        pthread_mutex_unlock(&peer->lock);

        if (reply[0] && send_all(peer->fd, reply, strlen(reply))) { break; }

        used = 0;
    }

    return NULL;
}

static void test_k4_if_cache_and_split_verification(void)
{
    int sockets[2];
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct if_peer peer = {.fd = sockets[1]};
    TEST_ASSERT(pthread_mutex_init(&peer.lock, NULL) == 0);
    pthread_t thread;
    TEST_ASSERT(pthread_create(&thread, NULL, serve_if, &peer) == 0);
    RIG *rig = rig_init(RIG_MODEL_K4);
    TEST_ASSERT(rig != NULL);
    /* Exercise the ordinary CAT path without hardware startup commands. */
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->timeout = 1500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    TEST_CHECK(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    const split_t reports[] = {RIG_SPLIT_OFF, RIG_SPLIT_ON};

    for (size_t i = 0; i < sizeof(reports) / sizeof(reports[0]); ++i)
    {
        split_t split;
        vfo_t tx;
        int rc = kenwood_get_split_vfo_if(rig, RIG_VFO_A, &split, &tx);
        TEST_CHECK(rc == RIG_OK && split == reports[i]);
        TEST_MSG("IF report %zu returned %d", i + 1, rc);
    }

    split_t split;
    vfo_t tx;
    int rc = kenwood_get_split_vfo_if(rig, RIG_VFO_A, &split, &tx);
    TEST_CHECK(rc == -RIG_ERJCTED);
    TEST_MSG("IF rejection returned %d", rc);

    const struct
    {
        vfo_t rx_vfo, tx_vfo;
        split_t split;
        int change;
    } cases[] =
    {
        {RIG_VFO_A, RIG_VFO_B, RIG_SPLIT_ON, 1},
        {RIG_VFO_A, RIG_VFO_B, RIG_SPLIT_ON, 0},
        {RIG_VFO_A, RIG_VFO_A, RIG_SPLIT_OFF, 1},
        {RIG_VFO_B, RIG_VFO_B, RIG_SPLIT_OFF, 0}
    };

    struct if_peer_state before = if_peer_snapshot(&peer);
    TEST_CHECK(before.queries == 3 && !before.split && before.ft_sets == 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        rc = rig->caps->set_split_vfo(rig, cases[i].rx_vfo, cases[i].split,
                                      cases[i].tx_vfo);
        struct if_peer_state after = if_peer_snapshot(&peer);
        TEST_CHECK(rc == RIG_OK);
        TEST_MSG("split case %zu returned %d", i + 1, rc);
        TEST_CHECK(after.split == cases[i].split);
        TEST_CHECK(after.ft_sets - before.ft_sets == cases[i].change);
        TEST_CHECK(after.ft_queries - before.ft_queries >= 2 + cases[i].change);
        TEST_MSG("split case %zu: FT queries=%d setters=%d readbacks after setter=%d",
                 i + 1, after.ft_queries - before.ft_queries,
                 after.ft_sets - before.ft_sets, after.readbacks);

        if (cases[i].change) { TEST_CHECK(after.readbacks >= 2); }

        before = after;
    }

    shutdown(sockets[0], SHUT_RDWR);
    pthread_join(thread, NULL);
    close(sockets[0]); close(sockets[1]);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    TEST_CHECK(peer.state.queries == 3 && peer.state.ft_sets == 2
               && peer.state.split == 0 && peer.state.unexpected == 0);
    pthread_mutex_destroy(&peer.lock);
}

static void test_k4_split_preserves_other_vfo(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.freq_b = 14075000; m.split = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    vfo_t current, tx;
    split_t split;
    TEST_CHECK(rig_get_vfo(rig, &current) == RIG_OK);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF,
                                 RIG_VFO_A) == RIG_OK);
    freq_t frequency = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == 14075000);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
               && split == RIG_SPLIT_OFF);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON,
                                 RIG_VFO_B) == RIG_OK);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
               && split == RIG_SPLIT_ON);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON,
                                 RIG_VFO_B) == RIG_OK);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF,
                                 RIG_VFO_A) == RIG_OK);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
               && split == RIG_SPLIT_OFF);
    pthread_mutex_lock(&m.lock);
    m.reject_split_enable = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON,
                                 RIG_VFO_B) == -RIG_ERJCTED);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
               && split == RIG_SPLIT_OFF);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == 14075000);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_B, 10136500) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.reject_split_enable = 0;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_get_vfo(rig, &current) == RIG_OK);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON,
                                 RIG_VFO_B) == RIG_OK);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
               && split == RIG_SPLIT_ON);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == 10136500);
    pthread_mutex_lock(&m.lock);
    m.reject_routing = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig->caps->set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF,
                                        RIG_VFO_A) == -RIG_ERJCTED);
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.ft_sets == 5 && m.fr_sets == 0 && m.fb_sets == 1);
    TEST_MSG("FT setters=%d FR setters=%d FB setters=%d", m.ft_sets, m.fr_sets,
             m.fb_sets);
}

static void test_k4_split_current_after_ptt(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.freq_b = 14075000;
    m.split = 1;
    m.mode[0] = 2;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    vfo_t current, tx;
    split_t split;
    TEST_ASSERT(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK
                && split == RIG_SPLIT_ON && tx == RIG_VFO_B);
    TEST_ASSERT(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_A);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 1000) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_B);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    TEST_ASSERT(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_B);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_CURR, 10138000) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.freq_a == 10138000 && m.freq_b == 14075000);
    pthread_mutex_unlock(&m.lock);

    /* A named write after release must not restore the transmit selection. */
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_ASSERT(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_B);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 10139000) == RIG_OK);
    rmode_t mode;
    pbwidth_t width;
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) == RIG_OK
               && mode == RIG_MODE_USB);

    /* RX takes effect but the readback is malformed. */
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_ASSERT(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_B);
    pthread_mutex_lock(&m.lock);
    m.invalid_recovery_ptt = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == -RIG_EPROTO);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 10140000) == -RIG_EPROTO);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(!m.tx && m.freq_a == 10139000);
    m.invalid_recovery_ptt = 0;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_CURR, 10141000) == RIG_OK);
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.freq_a == 10141000 && m.freq_b == 14075000 && m.split);
}

static void test_k4_split_current_aliases(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    const split_t requested[] = {RIG_SPLIT_OFF, RIG_SPLIT_ON, RIG_SPLIT_ON};
    const vfo_t transmit[] = {RIG_VFO_CURR, RIG_VFO_CURR, RIG_VFO_TX};

    for (size_t i = 0; i < 3; ++i)
    {
        pthread_mutex_lock(&m.lock);
        m.split = requested[i] == RIG_SPLIT_OFF;
        pthread_mutex_unlock(&m.lock);
        vfo_t current, tx;
        split_t split;
        TEST_CHECK(rig_get_vfo(rig, &current) == RIG_OK && current == RIG_VFO_A);
        TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
        TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, requested[i],
                                     transmit[i]) == RIG_OK);
        TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx) == RIG_OK);
        TEST_CHECK(split == requested[i]
                   && tx == (requested[i] ? RIG_VFO_B : RIG_VFO_A));
    }

    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.ft_sets == 3 && m.fr_sets == 0 && m.fb_sets == 0);
}

static void test_split_mode_and_data_vfo_isolation(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.data_mode[0] = 0;
    m.data_mode[1] = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);

    rmode_t mode;
    pbwidth_t width;
    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_B, RIG_MODE_RTTYR,
                                  RIG_PASSBAND_NOCHANGE) == RIG_OK);
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_B, &mode, &width) == RIG_OK
               && mode == RIG_MODE_RTTYR && width == 2400);
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_A, &mode, &width) == RIG_OK
               && mode == RIG_MODE_PKTUSB && width == 2400);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.split == 0 && m.ft_sets == 0);
    TEST_CHECK(m.mode[0] == 6 && m.data_mode[0] == 0 && m.mode[1] == 9 && m.data_mode[1] == 2);
    TEST_CHECK(m.mode_sets[0] == 0 && m.data_sets[0] == 0 && m.width_sets[1] == 0);
    m.mode[1] = 6;
    m.data_mode[1] = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_split_freq_mode(rig, RIG_VFO_B, 14074000, RIG_MODE_RTTYR,
                                       600) == RIG_OK);
    freq_t freq;
    TEST_CHECK(rig_get_split_freq_mode(rig, RIG_VFO_B, &freq, &mode, &width) == RIG_OK
               && freq == 14074000 && mode == RIG_MODE_RTTYR && width == 600);
    TEST_CHECK(rig_set_mode(rig, RIG_VFO_B, RIG_MODE_USB,
                            RIG_PASSBAND_NOCHANGE) == RIG_OK);
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_B, &mode, &width) == RIG_OK
               && mode == RIG_MODE_USB);
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_A, &mode, &width) == RIG_OK
               && mode == RIG_MODE_PKTUSB);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.mode_sets[0] == 0 && m.data_sets[0] == 0 && m.width_sets[0] == 0);
    TEST_CHECK(m.data_mode[1] == 2 && m.ft_sets == 1 && m.split == 1);
}

static void test_network_vox_report_group(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    const struct { int mode, data; const char *reply; int result, enabled; } cases[] =
    {
        {6, 0, "VXD0", RIG_OK, 0}, {6, 0, "VXD1", RIG_OK, 1},
        {6, 2, "VXC1", RIG_OK, 1}, {2, 0, "VXV1", RIG_OK, 1},
        {6, 0, "VXV1", -RIG_EPROTO, 0}, {6, 0, "VX1", -RIG_EPROTO, 0},
        {6, 0, "VXD2", -RIG_EPROTO, 0}, {6, 0, "VXD10", -RIG_EPROTO, 0}
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        pthread_mutex_lock(&m.lock);
        m.mode[0] = cases[i].mode;
        m.data_mode[0] = cases[i].data;
        m.vox_reply = cases[i].reply;
        pthread_mutex_unlock(&m.lock);
        int enabled = -1;
        TEST_CHECK(rig_get_func(rig, RIG_VFO_A, RIG_FUNC_VOX, &enabled) == cases[i].result);
        if (cases[i].result == RIG_OK) { TEST_CHECK(enabled == cases[i].enabled); }
    }

    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_native_power_units(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    const struct { const char *reply; unsigned mw; } cases[] =
    {
        {"PC001L", 100}, {"PC010L", 1000}, {"PC020L", 2000},
        {"PC050L", 5000}, {"PC100L", 10000}, {"PC001H", 1000},
        {"PC011H", 11000}, {"PC050H", 50000}, {"PC110H", 110000}
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        pthread_mutex_lock(&m.lock);
        strcpy(m.power_reply, cases[i].reply);
        pthread_mutex_unlock(&m.lock);
        value_t value = {0};
        TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                                 &value) == RIG_OK);
        unsigned mw = 0;
        TEST_CHECK(rig_power2mW(rig, &mw, value.f, 10136000,
                                RIG_MODE_PKTUSB) == RIG_OK);
        TEST_CHECK(mw == cases[i].mw);
        TEST_CHECK(rig_mW2power(rig, &value.f, cases[i].mw, 10136000,
                                RIG_MODE_PKTUSB) == RIG_OK);
        TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                                 value) == RIG_OK);
        char reply[32];
        TEST_CHECK(k4_network_query_fresh(rig, "PCX", reply, sizeof(reply)) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(!strcmp(m.power_set,
                           cases[i].mw == 1000 ? "PC010L" : cases[i].reply));
        pthread_mutex_unlock(&m.lock);
    }

    const char *invalid[] = {"PC0010", "PC010", "PC010Q", "PC0a0L", "PC000L",
                             "PC101L", "PC000H", "PC111H", "PC010L0", "PC101X"
                            };

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        pthread_mutex_lock(&m.lock);
        strcpy(m.power_reply, invalid[i]);
        pthread_mutex_unlock(&m.lock);
        value_t value = {0};
        TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                                 &value) == -RIG_EPROTO);
    }

    pthread_mutex_lock(&m.lock);
    strcpy(m.power_reply, "PC010X");
    m.power_set[0] = 0;
    pthread_mutex_unlock(&m.lock);
    value_t value = {.f = 1.0f / 110.0f};
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             &value) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             value) == -RIG_ENAVAIL);
    value.f = NAN;
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             value) == -RIG_EINVAL);
    value.f = -0.1f;
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             value) == -RIG_EINVAL);
    value.f = 1.1f;
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             value) == -RIG_EINVAL);
    TEST_CHECK(!m.power_set[0]);
    pthread_mutex_lock(&m.lock);
    strcpy(m.power_reply, "PC010L");
    pthread_mutex_unlock(&m.lock);
    value.f = 0;
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                             value) == -RIG_EINVAL);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_STRENGTH,
                             &value) == RIG_OK);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER_METER_WATTS,
                             &value) == RIG_OK && value.f == 110.0f);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER_METER,
                             &value) == RIG_OK && value.f == 1.0f);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 0 && m.audio_frames == 0);

    TEST_ASSERT(start(&m) == 0);
    m.no_pa = 1;
    rig = configure(&m, "Main");
    TEST_ASSERT(rig && rig_open(rig) == RIG_OK);
    for (unsigned mw = 5000; mw <= 10000; mw += 5000)
    {
        unsigned actual = 0;
        TEST_CHECK(rig_mW2power(rig, &value.f, mw, 10136000, RIG_MODE_PKTUSB) == RIG_OK);
        TEST_CHECK(rig_set_level(rig, RIG_VFO_A, RIG_LEVEL_RFPOWER, value) == RIG_OK);
        TEST_CHECK(rig_get_level(rig, RIG_VFO_A, RIG_LEVEL_RFPOWER, &value) == RIG_OK);
        TEST_CHECK(rig_power2mW(rig, &actual, value.f, 10136000, RIG_MODE_PKTUSB) == RIG_OK);
        TEST_CHECK(actual == mw);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(!strcmp(m.power_set, mw == 5000 ? "PC050L" : "PC100L"));
        pthread_mutex_unlock(&m.lock);
    }
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_meter_carrier_and_vfo_operations(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);

    value_t level = {0};
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_ALC, &level) == -RIG_ENAVAIL);
    TEST_CHECK(rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SWR, &level) == RIG_OK
               && level.f == 1.5f);
    dcd_t dcd = RIG_DCD_OFF;
    TEST_CHECK(rig->caps->dcd_type == RIG_DCD_NONE && rig->caps->get_dcd == NULL);
    TEST_CHECK(rig_get_dcd(rig, RIG_VFO_CURR, &dcd) == -RIG_ENAVAIL);

    freq_t initial, initial_b, frequency;
    TEST_ASSERT(rig_get_freq(rig, RIG_VFO_A, &initial) == RIG_OK);
    TEST_ASSERT(rig_get_freq(rig, RIG_VFO_B, &initial_b) == RIG_OK);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_UP) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
               && frequency == initial + 1);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_DOWN) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &frequency) == RIG_OK
               && frequency == initial);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_B, RIG_OP_UP) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == initial_b + 1);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_DOWN) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_B, &frequency) == RIG_OK
               && frequency == initial_b);

    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.bad == 0 && m.keys == 0);
}

static void test_tx_requires_cat_ptt_configuration(void)
{
    const char *types[] = {"None", "RTS", "DTR"};

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        hamlib_token_t token = rig_token_lookup(rig, "ptt_type");
        TEST_ASSERT(rig_set_conf(rig, token, types[i]) == RIG_OK);
        rig_stream_t *rx = NULL, *tx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        char log[2048] = "";
        rig_set_debug(RIG_DEBUG_ERR);
        vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
        int rc = open_stream(rig, 1, 12000, 2, 960, &tx);
        rig_set_debug_callback(previous, NULL);
        test_debug_init();
        TEST_CHECK(rc == -RIG_ECONF && tx == NULL);
        TEST_CHECK(strstr(log, "K4 backend TX audio requires CAT PTT") != NULL);
        TEST_MSG("diagnostic: %s", log);
        int16_t pcm[4];
        size_t got = 0;
        inject_audio(&m, 1);
        TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                                   NULL) == RIG_OK);
        TEST_CHECK(got == sizeof(pcm));
        TEST_ASSERT(rig_set_conf(rig, token, "RIG") == RIG_OK);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.connections == 1 && m.keys == 0 && m.audio_frames == 0);
    }
}

static void collect_drop_events(RIG *rig, rig_stream_t *tx,
                                uint64_t *samples, uint64_t *last_end)
{
    struct rig_stream_write_status event;

    while (rig_stream_wait_write_status(rig, tx, &event, 0) == RIG_OK)
    {
        TEST_CHECK(event.event == RIG_STREAM_WRITE_EVENT_OVERRUN);
        TEST_CHECK(event.dropped_samples > 0 && event.dropped_samples <= 240);
        TEST_CHECK(event.sample_index >= *last_end);
        *last_end = event.sample_index + event.dropped_samples;
        *samples += event.dropped_samples;
    }
}

static void test_tls_reader_hold_preserves_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 4096, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);

    struct read_hold hold = {0};
    TEST_ASSERT(pthread_cond_init(&hold.changed, NULL) == 0);
    pthread_mutex_lock(&m.lock);
    m.read_hold = &hold;
    pthread_mutex_unlock(&m.lock);

    int16_t pcm[2][480];
    for (size_t i = 0; i < 480; ++i)
    {
        pcm[0][i] = 1000;
        pcm[1][i] = 2000;
    }

    size_t wrote = 0;
    int rc = rig_stream_write(rig, tx, pcm[0], sizeof(pcm[0]), &wrote, 0, NULL);
    TEST_CHECK(rc == RIG_OK && wrote == sizeof(pcm[0]));

    int16_t received[240];
    size_t got = 0;
    rc = rig_stream_read(rig, rx, received, sizeof(received), &got, 3000, NULL);
    TEST_CHECK(rc == RIG_OK && got == sizeof(received));
    TEST_MSG("RX while the peer held reads: result=%d bytes=%zu", rc, got);

    if (rc == RIG_OK && got == sizeof(received))
    {
        for (size_t i = 0; i < 240; ++i) { TEST_CHECK(received[i] == READ_HOLD_MARKER); }
    }

    pthread_mutex_lock(&m.lock);
    TEST_CHECK(hold.active && m.captured == sizeof(pcm[0]));
    pthread_mutex_unlock(&m.lock);

    wrote = 0;
    rc = rig_stream_write(rig, tx, pcm[1], sizeof(pcm[1]), &wrote, 0, NULL);
    TEST_CHECK(rc == RIG_OK && wrote == sizeof(pcm[1]));

    pthread_mutex_lock(&m.lock);
    TEST_CHECK(hold.active && !hold.error && m.captured == sizeof(pcm[0]));
    TEST_MSG("peer hold active=%d error=%d captured=%zu", hold.active, hold.error, m.captured);
    hold.released = 1;
    pthread_cond_signal(&hold.changed);
    pthread_mutex_unlock(&m.lock);

    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.captured == sizeof(pcm) && !memcmp(m.capture, pcm, sizeof(pcm)));
    pthread_mutex_unlock(&m.lock);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    pthread_cond_destroy(&hold.changed);
}

static void test_tls_reader_stalls(void)
{
    const int pauses[] = {50, 200, 800, 2500};

    for (size_t scenario = 0; scenario < sizeof(pauses) / sizeof(pauses[0]);
            ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        /* A read pause alone does not force TCP backpressure on loopback. */
        int window = 1024;
        m.receive_window = window;
        TEST_ASSERT(setsockopt(m.listener, SOL_SOCKET, SO_RCVBUF, &window,
                               sizeof(window)) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
        char value[32] = "";
        TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_tcp_nodelay"), value,
                                 sizeof(value)) == RIG_OK);
        TEST_CHECK(atoi(value) != 0);
        TEST_MSG("TCP_NODELAY getter=%s", value);
        rig_stream_t *rx = NULL, *tx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
        int16_t pcm[480];
        size_t wrote = 99;

        for (size_t i = 0; i < 480; ++i) { pcm[i] = 1000; }

        TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0,
                                    NULL) == -RIG_ERJCTED);
        TEST_CHECK(wrote == 0 && captured(&m) == 0);
        TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.read_stall_ms = pauses[scenario];
        pthread_mutex_unlock(&m.lock);
        size_t accepted = 0;
        uint64_t event_samples = 0, last_event_end = 0;
        int first_failure = RIG_OK;
        int64_t largest_write_ms = 0;
        int64_t started = test_now_ms();
        unsigned frames = (unsigned)(pauses[scenario] + 800) / 20;

        for (unsigned f = 0; f < frames; ++f)
        {
            int64_t due = started + f * 20;
            int64_t remaining = due - test_now_ms();

            if (remaining > 0) { usleep((useconds_t)remaining * 1000); }

            for (size_t i = 0; i < 480; ++i) { pcm[i] = (int16_t)(1000 + f); }

            wrote = 0;
            int64_t before = test_now_ms();
            int rc = rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL);
            int64_t elapsed = test_now_ms() - before;

            if (elapsed > largest_write_ms) { largest_write_ms = elapsed; }

            if (rc == RIG_OK)
            {
                TEST_CHECK(wrote == sizeof(pcm));
                accepted += wrote;
            }
            else
            {
                TEST_CHECK(wrote == 0);

                if (first_failure == RIG_OK) { first_failure = rc; }
            }

            collect_drop_events(rig, tx, &event_samples, &last_event_end);
        }

        TEST_MSG("reader pause=%dms max feed=%lldms first failure=%d accepted=%zu",
                 pauses[scenario], (long long)largest_write_ms, first_failure, accepted);
        int tx_expired = first_failure < 0;
#ifdef __APPLE__

        if (scenario == 3 && !tx_expired)
        { TEST_MSG("macOS loopback receive window absorbed the 2500ms reader pause; no TCP pressure reached the backend"); }

#endif

        if (scenario < 3 || !tx_expired)
        {
            TEST_CHECK(first_failure == RIG_OK);
            TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
            collect_drop_events(rig, tx, &event_samples, &last_event_end);
            int64_t deadline = test_now_ms() + 1000;
            struct rig_stream_stats stats;
            TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);

            while (captured(&m) + stats.dropped_samples_overrun * 4 < accepted
                    && test_now_ms() < deadline) { usleep(1000); }

            TEST_CHECK(captured(&m) + stats.dropped_samples_overrun * 4 == accepted);
            TEST_CHECK(event_samples == stats.dropped_samples_overrun);
            TEST_CHECK(stats.write_events_dropped == 0);

            if (pauses[scenario] == 800)
            {
#ifdef __APPLE__

                if (!stats.dropped_samples_overrun)
                { TEST_MSG("macOS loopback receive window absorbed the 800ms reader pause; stale-drop pressure is covered on Linux"); }

#else
                TEST_CHECK(stats.dropped_samples_overrun > 0);
#endif
            }

            TEST_MSG("reader pause=%dms sent=%zu dropped=%llu events=%llu",
                     pauses[scenario], captured(&m),
                     (unsigned long long)stats.dropped_samples_overrun,
                     (unsigned long long)event_samples);
            pthread_mutex_lock(&m.lock);
            int previous = -1;

            for (size_t off = 0; off + 3 < m.captured; off += 4)
            {
                int sample = (int16_t)(m.capture[off] | ((unsigned)m.capture[off + 1] << 8));
                TEST_CHECK(sample >= previous);
                previous = sample;
            }

            pthread_mutex_unlock(&m.lock);
        }
        else
        {
            TEST_CHECK(first_failure < 0);
            TEST_CHECK(rig_stream_drain(rig, tx, 0) < 0);
            TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) < 0);
        }

#ifndef __APPLE__

        if (scenario == 3) { TEST_CHECK(tx_expired); }

#endif
        struct rig_stream_stats observed;
        TEST_ASSERT(rig_stream_get_stats(rig, tx, &observed) == RIG_OK);
        fprintf(stderr,
                "K4 fixture TX reader_pause_ms=%d max_feed_ms=%lld accepted_bytes=%zu "
                "captured_bytes=%zu dropped_samples=%llu event_samples=%llu tx_expired=%d tcp_nodelay=%d\n",
                pauses[scenario], (long long)largest_write_ms, accepted, captured(&m),
                (unsigned long long)observed.dropped_samples_overrun,
                (unsigned long long)event_samples, tx_expired, atoi(value));
        char reply[32];
        TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(!strcmp(reply, "FA00010136000"));
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(m.stall_done && m.stall_rx_frames > 0);
        pthread_mutex_unlock(&m.lock);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

        if (scenario == 3 && tx_expired)
        {
            TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
            TEST_CHECK(!strcmp(reply, "TQ0"));
        }

        /* Empty any RX accumulated while the peer was resuming reads. */
        size_t got = 0;
        int16_t receive[4800];

        while (rig_stream_read(rig, rx, receive, sizeof(receive), &got, 0,
                               NULL) == RIG_OK && got) {}

        pthread_mutex_lock(&m.lock);
        TEST_CHECK(audio_samples(&m, m.rx_sequence++, 240, 456) == 0);
        pthread_mutex_unlock(&m.lock);
        TEST_CHECK(rig_stream_read(rig, rx, receive, 480, &got, 1000, NULL) == RIG_OK
                   && got == 480);
        TEST_CHECK(receive[0] == 456);
        TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(m.connections == 1 && m.keys == 1 && m.unkeys >= 1);
        TEST_CHECK(m.audio_after_unkey == 0);
    }
}

/* A paced sender can retire native frames with an overrun event even when
 * every application byte was accepted. Map those ranges before comparing PCM. */
static void collect_tx_losses(RIG *rig, rig_stream_t *tx, unsigned char *lost,
                              size_t frames)
{
    struct rig_stream_write_status event;
    int rc;

    while ((rc = rig_stream_wait_write_status(rig, tx, &event, 0)) == RIG_OK)
    {
        TEST_ASSERT(event.event == RIG_STREAM_WRITE_EVENT_OVERRUN);
        TEST_ASSERT(event.dropped_samples && event.sample_index < frames
                    && event.dropped_samples <= frames - event.sample_index);
        for (size_t i = 0; i < event.dropped_samples; ++i)
        {
            size_t index = (size_t)event.sample_index + i;
            TEST_ASSERT(!lost[index]);
            lost[index] = 1;
        }
    }
    TEST_CHECK(rc == -RIG_ETIMEOUT);
}

static size_t finish_pcm_capture(RIG *rig, rig_stream_t *tx, struct radio *m,
                                 unsigned char *lost, size_t frames)
{
    TEST_ASSERT(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    /* A fresh reply on the same TCP connection orders the peer's capture
     * after the last audio packet retired by drain. */
    char reply[32];
    TEST_ASSERT(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    collect_tx_losses(rig, tx, lost, frames);
    size_t dropped = 0;
    for (size_t i = 0; i < frames; ++i) { dropped += lost[i]; }
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_ASSERT(stats.write_events_dropped == 0 && stats.dropped_samples_overrun == dropped);
    size_t bytes = captured(m);
    TEST_ASSERT(bytes == (frames - dropped) * 4 && bytes > 0);
    return bytes;
}

static void test_tx_partial_drain_abort_preserves_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    int16_t pcm[1200];

    for (size_t i = 0; i < 1200; ++i) { pcm[i] = (int16_t)(i - 600); }

    size_t written = 0;
    char log[2048] = "";
    rig_set_debug(RIG_DEBUG_ERR);
    vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
    int rc = rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 0, NULL);
    rig_set_debug_callback(previous, NULL);
    test_debug_init();
    TEST_CHECK(rc == -RIG_ERJCTED);
    TEST_CHECK(strstr(log, "CAT PTT ON has not been confirmed or was revoked") !=
               NULL);
    TEST_MSG("diagnostic: %s", log);
    TEST_CHECK(written == 0);
    TEST_CHECK(captured(&m) == 0);
    TEST_ASSERT(rig_stream_pause(rig, tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 0,
                                NULL) == RIG_OK);
    TEST_ASSERT(written == tx->ringbuf.capacity && written > 0 && written < sizeof(pcm));
    size_t total = written;
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_ASSERT(rig_stream_resume(rig, tx) == RIG_OK);

    while (total < sizeof(pcm))
    {
        written = 0;
        int ret = rig_stream_write(rig, tx, (unsigned char *)pcm + total,
                                   sizeof(pcm) - total, &written, 1000, NULL);
        TEST_CHECK(ret == RIG_OK);

        if (ret != RIG_OK || !written) { break; }

        total += written;
    }

    TEST_CHECK(total == sizeof(pcm));
    unsigned char lost[600] = {0};
    size_t bytes = finish_pcm_capture(rig, tx, &m, lost, sizeof(lost));
    size_t offset = 0;
    for (size_t i = 0; i < sizeof(lost); ++i)
    {
        if (lost[i]) { continue; }
        for (int ch = 0; ch < 2; ++ch)
        {
            TEST_CHECK((int16_t)(m.capture[offset] | ((unsigned)m.capture[offset + 1] << 8))
                       == pcm[2 * i + ch]);
            offset += 2;
        }
    }
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    written = 99;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &written, 0, NULL) < 0);
    TEST_CHECK(written == 0);
    rig_stream_close(rig, tx);
    inject_audio(&m, 1);
    int16_t audio[4];
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, audio, sizeof(audio), &got, 1000,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(audio));
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_ASSERT(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    char reply[32];
    TEST_ASSERT(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(captured(&m) == bytes);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 2 && m.unkeys >= 2 && m.tx == 0 && m.connections == 1);
    TEST_MSG("keys=%d unkeys=%d tx=%d connections=%d", m.keys, m.unkeys, m.tx,
             m.connections);
}

static void test_tls_reader_stall_with_tx_lead(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    m.receive_window = 1024;
    TEST_ASSERT(setsockopt(m.listener, SOL_SOCKET, SO_RCVBUF,
                           &m.receive_window, sizeof(m.receive_window)) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "net_tx_lead_ms"),
                             "100") == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_tx_backlog_ms"),
                             "50") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 12000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    char log[2048] = "";
    rig_set_debug(RIG_DEBUG_ERR);
    vprintf_cb_t previous = rig_set_debug_callback(capture_open_error, log);
    pthread_mutex_lock(&m.lock);
    m.read_stall_ms = 800;
    pthread_mutex_unlock(&m.lock);
    int64_t started = test_now_ms();
    size_t accepted = 0;
    int failure = RIG_OK;
    int16_t pcm[480];

    for (int frame = 0; frame < 70; ++frame)
    {
        int64_t due = started + (frame + 1) * 20 - 100;
        int64_t wait = due - test_now_ms();

        if (wait > 0) { usleep((useconds_t)wait * 1000); }

        for (int i = 0; i < 480; ++i) { pcm[i] = (int16_t)(1000 + frame); }

        size_t wrote = 0;
        int rc = rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL);
        accepted += wrote;

        if (rc != RIG_OK) { failure = rc; break; }

        TEST_CHECK(wrote == sizeof(pcm));
    }

    int drained = rig_stream_drain(rig, tx, 2000);
    char reply[32];
    int cat_result = k4_network_query_fresh(rig, "FA", reply, sizeof(reply));
    rig_set_debug_callback(previous, NULL);
    test_debug_init();
    int attempted_record_expired = strstr(log,
                                          "incomplete buffered TX record deadline exhausted") != NULL;

    if (failure == RIG_OK && drained == RIG_OK)
    {
        await_capture(&m, accepted);
        struct rig_stream_stats stats;
        TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
        TEST_CHECK(stats.overruns == 0 && stats.dropped_samples_overrun == 0);
        TEST_CHECK(cat_result == RIG_OK);
        TEST_MSG("read hold was absorbed by host/TCP buffers; TLS WANT expiry not exercised");
    }
    else
    {
        TEST_CHECK(drained < 0);
        size_t wrote = 99;
        TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0
                   && wrote == 0);
        TEST_CHECK(strstr(log, "deadline") || strstr(log, "TX sender lead exhausted"));

        if (attempted_record_expired)
        {
            /* An immutable attempted TLS record cannot be replaced by CAT.
             * The connection must fail, even if no plaintext was accepted. */
            TEST_CHECK(cat_result < 0);
            TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) < 0);
        }
        else
        {
            TEST_CHECK(cat_result == RIG_OK);
            size_t got = 0;

            while (rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 0, NULL) == RIG_OK
                    && got) {}

            inject_audio(&m, 1);
            TEST_CHECK(rig_stream_read(rig, rx, pcm, 8, &got, 1000, NULL) == RIG_OK
                       && got == 8);
            TEST_MSG("pre-write sender deadline exercised; TLS WANT expiry not exercised");
        }
    }

    fprintf(stderr,
            "K4 buffered read hold: accepted_bytes=%zu captured_bytes=%zu write_result=%d "
            "drain_result=%d CAT_result=%d attempted_TLS_record_expiry=%d\n",
            accepted, captured(&m), failure, drained, cat_result, attempted_record_expired);
    rig_stream_close(rig, tx);
    rig_stream_close(rig, rx);
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.stall_done && m.stall_rx_frames > 0);
    TEST_CHECK(m.bad == 0 && m.audio_after_unkey == 0 && m.connections == 1);
    TEST_CHECK(m.captured <= accepted);

    for (size_t offset = 0; offset + 1 < m.captured; offset += 2)
    {
        int16_t observed = (int16_t)(m.capture[offset] | ((unsigned)m.capture[offset +
            1] << 8));
        TEST_CHECK(observed == (int16_t)(1000 + offset / 960));
    }
}

struct ptt_call
{
    RIG *rig;
    int result;
};

static void *ptt_on(void *opaque)
{
    struct ptt_call *call = opaque;
    call->result = rig_set_ptt(call->rig, RIG_VFO_CURR, RIG_PTT_ON);
    return NULL;
}

struct confirmation_release
{
    struct radio *radio;
    int delay_ms, audio_before_confirmation;
};

static void *release_confirmation(void *opaque)
{
    struct confirmation_release *release = opaque;
    usleep((useconds_t)release->delay_ms * 1000);
    pthread_mutex_lock(&release->radio->lock);
    release->audio_before_confirmation = release->radio->audio_frames;
    release->radio->hold_ptt_reply = 0;
    cat(release->radio, "TQ1;");
    pthread_mutex_unlock(&release->radio->lock);
    return NULL;
}

static void test_first_write_waits_for_ptt_confirmation(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.hold_ptt_reply = 1;
    pthread_mutex_unlock(&m.lock);
    struct ptt_call call = {rig, RIG_OK};
    pthread_t on_thread, release_thread;
    TEST_ASSERT(pthread_create(&on_thread, NULL, ptt_on, &call) == 0);
    int waiting = 0;

    for (int i = 0; i < 1000 && !waiting; ++i)
    {
        pthread_mutex_lock(&m.lock);
        waiting = m.waiting_ptt_reply;
        pthread_mutex_unlock(&m.lock);

        if (!waiting) { usleep(1000); }
    }

    TEST_ASSERT(waiting);
    struct confirmation_release release = {&m, 150, -1};
    TEST_ASSERT(pthread_create(&release_thread, NULL, release_confirmation,
                               &release) == 0);
    int16_t pcm[480];

    for (size_t i = 0; i < 480; ++i) { pcm[i] = 1000; }

    size_t wrote = 0;
    int64_t before = test_now_ms();
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    int64_t elapsed = test_now_ms() - before;
    pthread_join(release_thread, NULL);
    pthread_join(on_thread, NULL);
    TEST_CHECK(elapsed >= 100 && elapsed < 1000);
    TEST_CHECK(call.result == RIG_OK && wrote == sizeof(pcm));
    TEST_CHECK(release.audio_before_confirmation == 0);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_capture(&m, sizeof(pcm));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig); rig_cleanup(rig); stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.audio_after_unkey == 0);
}

static void test_first_write_ptt_wait_is_bounded(void)
{
    const int caller_timeouts[] = {2000, -1};

    for (size_t scenario = 0;
            scenario < sizeof(caller_timeouts) / sizeof(caller_timeouts[0]); ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_ptt_wait_ms"),
                                 "500") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *tx = NULL;
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.hold_ptt_reply = 1;
        pthread_mutex_unlock(&m.lock);
        struct ptt_call call = {rig, RIG_OK};
        pthread_t on_thread, release_thread;
        TEST_ASSERT(pthread_create(&on_thread, NULL, ptt_on, &call) == 0);
        int waiting = 0;

        for (int i = 0; i < 1000 && !waiting; ++i)
        {
            pthread_mutex_lock(&m.lock);
            waiting = m.waiting_ptt_reply;
            pthread_mutex_unlock(&m.lock);

            if (!waiting) { usleep(1000); }
        }

        TEST_ASSERT(waiting);
        struct confirmation_release release = {&m, 800, -1};
        TEST_ASSERT(pthread_create(&release_thread, NULL, release_confirmation,
                                   &release) == 0);
        int16_t pcm[4] = {1000, 1000, 1000, 1000};
        size_t wrote = 99;
        int64_t before = test_now_ms();
        TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote,
                                    caller_timeouts[scenario], NULL) == -RIG_ETIMEOUT);
        int64_t elapsed = test_now_ms() - before;
        TEST_CHECK(elapsed >= 400 && elapsed < 750);
        TEST_MSG("caller timeout=%dms confirmation wait=%lldms",
                 caller_timeouts[scenario], (long long)elapsed);
        TEST_CHECK(wrote == 0 && captured(&m) == 0);
        pthread_join(release_thread, NULL);
        pthread_join(on_thread, NULL);
        TEST_CHECK(call.result == -RIG_ETIMEOUT
                   && release.audio_before_confirmation == 0);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_close(rig); rig_cleanup(rig); stop(&m);
        TEST_CHECK(m.audio_frames == 0 && m.keys == 1 && m.unkeys >= 1);
    }
}

static void test_close_fences_inflight_ptt_ack(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.hold_ptt_reply = 1;
    pthread_mutex_unlock(&m.lock);
    pthread_t thread;
    struct ptt_call call = {rig, RIG_OK};
    TEST_ASSERT(pthread_create(&thread, NULL, ptt_on, &call) == 0);
    int waiting = 0;

    for (int i = 0; i < 100 && !waiting; ++i)
    {
        pthread_mutex_lock(&m.lock);
        waiting = m.waiting_ptt_reply;
        pthread_mutex_unlock(&m.lock);

        if (!waiting) { usleep(10000); }
    }

    TEST_CHECK(waiting);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.hold_ptt_reply = 0;
    TEST_CHECK(cat(&m, "TQ1;") == 0);
    pthread_mutex_unlock(&m.lock);
    pthread_join(thread, NULL);
    TEST_CHECK(call.result < 0);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.tx == 0 && m.audio_frames == 0);
}

static void test_delayed_ptt_transition(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.transition_reads = 3;
    m.hold_after_transition_read = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    pthread_t thread;
    struct ptt_call call = {rig, RIG_OK};
    TEST_ASSERT(pthread_create(&thread, NULL, ptt_on, &call) == 0);
    int waiting = 0;

    for (int i = 0; i < 100 && !waiting; ++i)
    {
        pthread_mutex_lock(&m.lock);
        waiting = m.ptt_queries > 0;
        pthread_mutex_unlock(&m.lock);

        if (!waiting) { usleep(1000); }
    }

    TEST_CHECK(waiting);
    int16_t pcm[4] = {1, 1, 1, 1};
    size_t wrote = 99;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    pthread_mutex_lock(&m.lock);
    m.hold_ptt_reply = 0;

    if (m.waiting_ptt_reply) { cat(&m, "TQ0;"); }

    pthread_mutex_unlock(&m.lock);
    pthread_join(thread, NULL);
    TEST_CHECK(call.result == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    TEST_CHECK(wrote == sizeof(pcm));
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_capture(&m, sizeof(pcm));
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.ptt_queries >= 8);
}

static void test_external_rx_revokes_audio_authority(void)
{
    for (int scenario = 0; scenario < 4; ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL, *tx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        cat(&m, "TQ1;");
        pthread_mutex_unlock(&m.lock);
        char reply[32];
        TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        int16_t pcm[24000] = {1, 1};
        size_t wrote = 99;
        TEST_CHECK(rig_stream_write(rig, tx, pcm, 8, &wrote, 0, NULL) < 0
                   && wrote == 0);
        pthread_mutex_lock(&m.lock);
        m.off_after_confirmation = scenario >= 2 ? scenario - 1 : 0;
        pthread_mutex_unlock(&m.lock);
        int rc = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON);

        if (scenario >= 2) { TEST_CHECK(rc < 0); }
        else
        {
            TEST_CHECK(rc == RIG_OK);
            TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                        NULL) == RIG_OK);
            TEST_CHECK(wrote == sizeof(pcm));

            for (int i = 0; i < 100 && captured(&m) < 960; ++i) { usleep(1000); }

            TEST_CHECK(captured(&m) >= 960);
            pthread_mutex_lock(&m.lock);
            cat(&m, scenario ? "RX;" : "TQ0;");
            pthread_mutex_unlock(&m.lock);
        }

        TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(!strcmp(reply, "TQ0"));
        size_t stopped_at = captured(&m);
        usleep(60000);
        TEST_CHECK(captured(&m) == stopped_at);
        TEST_CHECK(rig_stream_write(rig, tx, pcm, 8, &wrote, 0, NULL) < 0
                   && wrote == 0);
        TEST_CHECK(rig_stream_drain(rig, tx, 0) < 0);
        /* Recovery can run after the frontend check but before this hook. */
        TEST_CHECK(rig->caps->stream_drain(rig, tx, 0) < 0);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) < 0);
        inject_audio(&m, 1);
        size_t got = 0;
        TEST_CHECK(rig_stream_read(rig, rx, pcm, 8, &got, 1000, NULL) == RIG_OK
                   && got == 8);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        usleep(60000);
        TEST_CHECK(captured(&m) == stopped_at);
        TEST_CHECK(rig_stream_write(rig, tx, pcm, 8, &wrote, 1000, NULL) == RIG_OK
                   && wrote == 8);
        TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
        await_capture(&m, stopped_at + 8);
        TEST_CHECK(captured(&m) == stopped_at + 8);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 2 && m.unkeys >= 2 && m.tx == 0);
    }
}

static void test_external_rx_before_tx_stream_open(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    cat(&m, "TQ0;");
    pthread_mutex_unlock(&m.lock);
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "TQ0"));
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    int16_t pcm[4] = {1, 1, 1, 1};
    size_t wrote = 99;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0
               && wrote == 0);
    TEST_CHECK(captured(&m) == 0);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_capture(&m, sizeof(pcm));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 2 && m.unkeys >= 2 && m.tx == 0);
}

static void test_late_ptt_confirmation(void)
{
    for (int late_on = 0; late_on < 2; ++late_on)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_ptt_wait_ms"),
                                 "500") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *tx = NULL;
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);

        if (!late_on) { TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK); }

        pthread_mutex_lock(&m.lock);
        m.ptt_reply_delay_ms[late_on] = 600;
        pthread_mutex_unlock(&m.lock);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, late_on ? RIG_PTT_ON : RIG_PTT_OFF)
                   == (late_on ? -RIG_ETIMEOUT : RIG_OK));
        ptt_t ptt = RIG_PTT_ON;
        TEST_CHECK(rig_get_ptt(rig, RIG_VFO_CURR, &ptt) == RIG_OK
                   && ptt == RIG_PTT_OFF);
        int16_t pcm[4] = {1, 1, 1, 1};
        size_t wrote = 99;
        TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0
                   && wrote == 0);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.tx == 0 && m.audio_frames == 0);
    }
}

static void test_ptt_refusal_preserves_cat_and_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.refuse_tx = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == -RIG_ETIMEOUT);
    int16_t pcm[4] = {1000, 1000, 1000, 1000};
    size_t wrote = 99;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == -RIG_ENAVAIL);
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    inject_audio(&m, 1);
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(pcm) && pcm[0] == -32768 && pcm[2] == 1234);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "TQ0"));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.tx == 0 && m.audio_frames == 0);
}

static void test_band_change_requires_confirmed_rx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    freq_t freq;
    TEST_ASSERT(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK && freq == 10136000);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_ASSERT(rig_set_freq(rig, RIG_VFO_A, 10136500) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.tx && m.unkeys == 0 && m.freq_a == 10136500);
    m.refuse_rx = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14074000) < 0);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.tx && m.unkeys > 0 && m.fa_sets == 1 && m.freq_a == 10136500);
    m.refuse_rx = 0;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14074000) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(!m.tx && m.freq_a == 14074000 && m.fa_sets == 2);
    pthread_mutex_unlock(&m.lock);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_invalid_ptt_readback(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.invalid_ptt = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == -RIG_EPROTO);
    ptt_t ptt = RIG_PTT_ON;
    TEST_CHECK(rig_get_ptt(rig, RIG_VFO_CURR, &ptt) == RIG_OK
               && ptt == RIG_PTT_OFF);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.audio_frames == 0);
}

struct pacing_fixture
{
    pthread_mutex_t lock;
    int enabled, stalled, done, result, close_stream, delay_ms;
    RIG *rig;
    rig_stream_t *tx;
};

static int stall_cat_send(enum rig_debug_level_e level, rig_ptr_t opaque,
                          const char *format, va_list arguments)
{
    struct pacing_fixture *fixture = opaque;
    char text[512];
    (void)level;
    int count = vsnprintf(text, sizeof(text), format, arguments);
    pthread_mutex_lock(&fixture->lock);
    int stall = fixture->enabled && !fixture->stalled && strstr(text, " SEND FA;");

    if (stall) { fixture->stalled = 1; }

    pthread_mutex_unlock(&fixture->lock);

    if (stall)
    {
        usleep((useconds_t)(fixture->delay_ms ? fixture->delay_ms : 800) * 1000);
    }

    if (level == RIG_DEBUG_ERR) { fputs(text, stderr); }

    return count;
}

static void *join_pacing_recovery(void *opaque)
{
    struct pacing_fixture *fixture = opaque;
    int rc = fixture->close_stream ? rig_stream_close(fixture->rig, fixture->tx)
             : rig_set_ptt(fixture->rig, RIG_VFO_CURR, RIG_PTT_OFF);
    pthread_mutex_lock(&fixture->lock);
    fixture->result = rc;
    fixture->done = 1;
    pthread_mutex_unlock(&fixture->lock);
    return NULL;
}

static void await_playout(struct radio *m, size_t samples)
{
    int64_t until = test_now_ms() + 2000;
    size_t played = 0;

    do
    {
        pthread_mutex_lock(&m->lock);
        played = m->playout.cursor;
        pthread_mutex_unlock(&m->lock);

        if (played >= samples) { break; }

        usleep(1000);
    }
    while (test_now_ms() < until);

    TEST_CHECK(played == samples);
    TEST_MSG("clock consumed %zu samples, expected %zu", played, samples);
}

static void test_clocked_tx_preserves_sample_timeline(void)
{
    enum { FRAMES = 40, SAMPLES = FRAMES * 240 };
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    TEST_ASSERT(start_playout(&m, SAMPLES) == 0);
    struct pacing_fixture fixture = {0};
    pthread_mutex_init(&fixture.lock, NULL);
    fixture.delay_ms = 80;
    rig_set_debug(RIG_DEBUG_VERBOSE);
    vprintf_cb_t previous = rig_set_debug_callback(stall_cat_send, &fixture);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    int16_t pcm[SAMPLES * 2];

    for (size_t i = 0; i < SAMPLES; ++i)
    {
        pcm[2 * i] = (int16_t)(1000 + i / 240);
        pcm[2 * i + 1] = -pcm[2 * i];
    }

    size_t wrote = 0;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    TEST_CHECK(wrote == sizeof(pcm));

    for (int i = 0; i < 1000 && captured(&m) < 1920; ++i) { usleep(1000); }

    TEST_CHECK(captured(&m) >= 1920);
    pthread_mutex_lock(&fixture.lock);
    fixture.enabled = 1;
    pthread_mutex_unlock(&fixture.lock);
    /* Reuse the existing bounded scheduler-stall hook: peer read pauses do not
     * reliably reach TCP backpressure on every host. The contract below uses
     * only public drop positions, wire sequences, PCM, and clocked playout. */
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    unsigned char dropped[SAMPLES] = {0};
    size_t losses = 0;
    struct rig_stream_write_status event;

    while (rig_stream_wait_write_status(rig, tx, &event, 0) == RIG_OK)
    {
        TEST_CHECK(event.event == RIG_STREAM_WRITE_EVENT_OVERRUN);
        TEST_CHECK(event.sample_index + event.dropped_samples <= SAMPLES);

        if (event.sample_index + event.dropped_samples > SAMPLES) { break; }

        for (size_t i = 0; i < event.dropped_samples; ++i)
        {
            TEST_CHECK(dropped[event.sample_index + i] == 0);
            dropped[event.sample_index + i] = 1;
            ++losses;
        }
    }

    TEST_CHECK(losses > 0 && losses < SAMPLES / 2);
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.dropped_samples_overrun == losses
               && stats.write_events_dropped == 0);
    TEST_MSG("reported lost samples=%llu observed events=%zu lost events=%llu",
             (unsigned long long)stats.dropped_samples_overrun, losses,
             (unsigned long long)stats.write_events_dropped);
    await_playout(&m, SAMPLES);
    pthread_mutex_lock(&m.lock);
    size_t mismatches = 0, first_mismatch = SAMPLES;

    for (size_t i = 0; i < SAMPLES; ++i)
    {
        int16_t left = dropped[i] ? 0 : pcm[2 * i];
        int16_t right = dropped[i] ? 0 : pcm[2 * i + 1];

        if (m.playout.output[i][0] != left || m.playout.output[i][1] != right)
        {
            if (!mismatches) { first_mismatch = i; }

            ++mismatches;
        }
    }

    TEST_CHECK(mismatches == 0);

    if (first_mismatch < SAMPLES)
    {
        TEST_MSG("first mismatch sample=%zu dropped=%u actual=(%d,%d) expected=(%d,%d)",
                 first_mismatch, dropped[first_mismatch],
                 m.playout.output[first_mismatch][0], m.playout.output[first_mismatch][1],
                 dropped[first_mismatch] ? 0 : pcm[2 * first_mismatch],
                 dropped[first_mismatch] ? 0 : pcm[2 * first_mismatch + 1]);
    }

    TEST_CHECK(m.playout.late == 0 && m.playout.overflow == 0);
    TEST_CHECK(m.playout.played + losses == SAMPLES);
    fprintf(stderr,
            "K4 clocked TX samples=%d dropped=%zu played=%zu misplaced=%zu late=%zu overflow=%zu "
            "captured_bytes=%zu frames=%d last_sequence=%u last_start=%zu capacity=%zu keys=%d unkeys=%d\n",
            SAMPLES, losses, m.playout.played, mismatches, m.playout.late,
            m.playout.overflow, m.captured, m.audio_frames, m.playout.last_sequence,
            m.playout.next_sample, m.playout.capacity, m.keys, m.unkeys);
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig); rig_cleanup(rig);
    rig_set_debug_callback(previous, NULL);
    test_debug_init();
    stop(&m);
    pthread_mutex_destroy(&fixture.lock);
}

static void test_clocked_tx_lead_delivers_full_waveform(void)
{
    enum { SAMPLES = 9600 };

    for (int lead = 100; lead <= 200; lead += 100)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        TEST_ASSERT(start_playout(&m, SAMPLES) == 0);
        pthread_mutex_lock(&m.lock);
        m.playout.capacity = 6000;
        pthread_mutex_unlock(&m.lock);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
        hamlib_token_t token = rig_token_lookup(rig, "net_tx_lead_ms");
        char value[16];
        snprintf(value, sizeof(value), "%d", lead);
        TEST_CHECK(rig_set_conf(rig, token, "100x") == -RIG_EINVAL);
        TEST_ASSERT(rig_set_conf(rig, token, value) == RIG_OK);
        rig_stream_t *tx = NULL;
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
        TEST_ASSERT(rig_set_conf(rig, token, "0") == RIG_OK);
        TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        int16_t pcm[SAMPLES * 2];

        for (size_t i = 0; i < SAMPLES; ++i)
        { pcm[2 * i] = (int16_t)(1000 + i / 240); pcm[2 * i + 1] = -pcm[2 * i]; }

        size_t wrote = 0;
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                     NULL) == RIG_OK);
        TEST_ASSERT(wrote == sizeof(pcm));

        int64_t until = test_now_ms() + 2000;

        while (captured(&m) < (size_t)lead * 48 && test_now_ms() < until) { usleep(1000); }

        TEST_ASSERT(captured(&m) >= (size_t)lead * 48);
        char reply[32];
        TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(!strcmp(reply, "FA00010136000"));
        int drain = rig_stream_drain(rig, tx, 2000);
        TEST_CHECK(drain == RIG_OK);
        TEST_MSG("lead=%d ms drain=%d captured=%zu", lead, drain, captured(&m));
        await_playout(&m, SAMPLES);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(m.captured == sizeof(pcm));
        TEST_CHECK(m.playout.played == SAMPLES && m.playout.late == 0
                   && m.playout.overflow == 0);
        TEST_CHECK(memcmp(m.playout.output, pcm, sizeof(pcm)) == 0);
        pthread_mutex_unlock(&m.lock);
        struct rig_stream_stats stats;
        TEST_CHECK(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
        TEST_CHECK(stats.overruns == 0 && stats.dropped_samples_overrun == 0);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_close(rig); rig_cleanup(rig); stop(&m);
    }
}

static void test_raw_short_tx_tail(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig && rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 4096, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    /* After a full packet the 11-frame tail is due at 1020 ms. It can
     * still be sent at 1022 ms, even though its wire duration is under 1 ms. */
    int64_t next = 1000;
    TEST_CHECK(k4_tx_advance_clock(&next, 1000, 240) == 1020);
    TEST_CHECK(next == 1020);
    TEST_CHECK(k4_tx_advance_clock(&next, 1000, 251) == 1040);
    TEST_CHECK(next == 1020);

    int16_t pcm[11 * 2];

    for (size_t i = 0; i < 11 * 2; ++i) { pcm[i] = (int16_t)i; }

    size_t wrote = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                 NULL) == RIG_OK);
    TEST_ASSERT(wrote == sizeof(pcm));
    TEST_ASSERT(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_capture(&m, sizeof(pcm));
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.audio_frames == 1 && !memcmp(m.capture, pcm, sizeof(pcm)));
    pthread_mutex_unlock(&m.lock);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig); rig_cleanup(rig); stop(&m);
}

static void test_drained_tx_restarts_after_idle(void)
{
    for (int lead = 0; lead <= 100; lead += 100)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "net_tx_lead_ms"),
                                 lead ? "100" : "0") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *tx = NULL;
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 4096, &tx) == RIG_OK);
        TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        int16_t pcm[240 * 2] = {0};
        size_t wrote = 0;
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                     NULL) == RIG_OK);
        TEST_ASSERT(wrote == sizeof(pcm));

        if (lead) { TEST_ASSERT(rig_stream_drain(rig, tx, -1) == RIG_OK); }

        await_capture(&m, sizeof(pcm));
        usleep(120000);
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                     NULL) == RIG_OK);
        TEST_ASSERT(wrote == sizeof(pcm));
        TEST_ASSERT(rig_stream_drain(rig, tx, -1) == RIG_OK);
        size_t expected = sizeof(pcm);

        if (!lead)
        {
            /* The second packet belongs to the original, now late burst. */
            struct rig_stream_write_status loss = {0};
            TEST_ASSERT(rig_stream_wait_write_status(rig, tx, &loss, 0) == RIG_OK);
            TEST_CHECK(loss.event == RIG_STREAM_WRITE_EVENT_OVERRUN);
            TEST_CHECK(loss.sample_index == 240 && loss.dropped_samples == 240);
            struct rig_stream_stats stats;
            TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
            TEST_CHECK(stats.dropped_samples_overrun == 240);
        }
        else { expected += sizeof(pcm); }

        await_capture(&m, expected);
        usleep(120000);
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                     NULL) == RIG_OK);
        TEST_ASSERT(wrote == sizeof(pcm));
        TEST_ASSERT(rig_stream_drain(rig, tx, -1) == RIG_OK);
        await_capture(&m, expected + sizeof(pcm));
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        rig_close(rig); rig_cleanup(rig); stop(&m);
    }
}

static void test_tx_lead_exhaustion_fails_drain(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "net_tx_lead_ms"),
                             "100") == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 12000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    int16_t pcm[1200 * 2] = {0};
    size_t wrote = 0;
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                 NULL) == RIG_OK);
    TEST_ASSERT(wrote == sizeof(pcm));
    await_capture(&m, sizeof(pcm));
    usleep(150000);
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 960, &wrote, 1000, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == -RIG_EIO);
    struct rig_stream_write_status loss = {0};
    TEST_ASSERT(rig_stream_wait_write_status(rig, tx, &loss, 0) == RIG_OK);
    TEST_CHECK(loss.event == RIG_STREAM_WRITE_EVENT_OVERRUN);
    TEST_CHECK(loss.sample_index == 1200 && loss.dropped_samples == 240);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);

    for (int i = 0; i < 100 && captured(&m) < sizeof(pcm); ++i) { usleep(1000); }

    size_t before = captured(&m);
    TEST_ASSERT(before == sizeof(pcm));
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 12000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);

    for (int i = 0; i < 480; ++i) { pcm[i] = (int16_t)(12000 + i); }

    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 960, &wrote, 1000, NULL) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);

    for (int i = 0; i < 100 && captured(&m) < before + 960; ++i) { usleep(1000); }

    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.captured == before + 960);
    TEST_CHECK(!memcmp(m.capture + before, pcm, 960));
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig); rig_cleanup(rig); stop(&m);
}

static int release_audio_on_rx(enum rig_debug_level_e level, rig_ptr_t opaque,
                               const char *format, va_list arguments)
{
    struct radio *m = opaque;
    char text[512];
    int count = vsnprintf(text, sizeof(text), format, arguments);

    if (strstr(text, " SEND RX; result=0 "))
    {
        pthread_mutex_lock(&m->lock);
        m->hold_audio = 0;
        pthread_mutex_unlock(&m->lock);
    }

    if (level == RIG_DEBUG_ERR) { fputs(text, stderr); }

    return count;
}

static void check_clocked_halt_restart_discards_old_audio(int lead_ms)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    TEST_ASSERT(start_playout(&m, 4800) == 0);

    if (lead_ms)
    {
        pthread_mutex_lock(&m.lock);
        m.playout.capacity = 6000;
        pthread_mutex_unlock(&m.lock);
    }

    rig_set_debug(RIG_DEBUG_VERBOSE);
    vprintf_cb_t previous = rig_set_debug_callback(release_audio_on_rx, &m);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    char lead[16];
    snprintf(lead, sizeof(lead), "%d", lead_ms);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "net_tx_lead_ms"),
                             lead) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    int16_t pcm[9600];

    for (size_t i = 0; i < 9600; ++i) { pcm[i] = 1000; }

    pthread_mutex_lock(&m.lock);
    m.hold_audio = 1;
    pthread_mutex_unlock(&m.lock);
    size_t wrote = 0;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    TEST_CHECK(wrote == sizeof(pcm));

    int64_t until = test_now_ms() + 2000;
    int held = 0;

    while (!held && test_now_ms() < until)
    {
        pthread_mutex_lock(&m.lock);
        held = m.audio_held;
        pthread_mutex_unlock(&m.lock);

        if (!held) { usleep(1000); }
    }

    TEST_ASSERT(held);
    size_t before_halt = captured(&m);
    int64_t began = test_now_ms();
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    int64_t halt_ms = test_now_ms() - began;
    TEST_CHECK(halt_ms < 1500);
    char reply[32];
    TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "TQ0"));
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.captured > before_halt && m.playout.discarded > 0);
    TEST_MSG("Halt elapsed_ms=%lld before_bytes=%zu after_bytes=%zu flushed_samples=%zu "
             "played=%zu keyed=%d keys=%d unkeys=%d", (long long)halt_ms,
             before_halt, m.captured, m.playout.discarded, m.playout.played,
             m.playout.keyed, m.keys, m.unkeys);
    size_t stopped_at = m.playout.played;
    TEST_CHECK(!m.playout.keyed);
    pthread_mutex_unlock(&m.lock);
    usleep(50000);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(m.playout.played == stopped_at);
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    m.playout.limit = 1920;
    pthread_mutex_unlock(&m.lock);

    for (size_t i = 0; i < 3840; ++i) { pcm[i] = i % 2 ? -3000 : 3000; }

    TEST_CHECK(rig_stream_write(rig, tx, pcm, 7680, &wrote, 1000, NULL) == RIG_OK);
    TEST_CHECK(wrote == 7680);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_playout(&m, 1920);
    pthread_mutex_lock(&m.lock);
    size_t mismatches = 0, first_mismatch = 1920;

    for (size_t i = 0; i < 1920; ++i)
    {
        if (m.playout.output[i][0] != 3000 || m.playout.output[i][1] != -3000)
        {
            if (!mismatches) { first_mismatch = i; }

            ++mismatches;
        }
    }

    TEST_CHECK(mismatches == 0);

    if (first_mismatch < 1920)
    {
        TEST_MSG("replacement first mismatch sample=%zu actual=(%d,%d) expected=(3000,-3000)",
                 first_mismatch, m.playout.output[first_mismatch][0],
                 m.playout.output[first_mismatch][1]);
    }

    TEST_CHECK(m.playout.late == 0 && m.playout.overflow == 0);
    fprintf(stderr,
            "K4 clocked Halt lead_ms=%d elapsed_ms=%lld flushed_samples=%zu replacement_mismatches=%zu "
            "lifetime=%d cursor=%zu played=%zu late=%zu overflow=%zu captured_bytes=%zu frames=%d keys=%d unkeys=%d\n",
            lead_ms, (long long)halt_ms, m.playout.discarded, mismatches,
            m.playout.lifetime,
            m.playout.cursor, m.playout.played, m.playout.late, m.playout.overflow,
            m.captured, m.audio_frames, m.keys, m.unkeys);
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    inject_audio(&m, 1);
    int16_t received[2400];
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, received, sizeof(received), &got, 1000,
                               NULL) == RIG_OK && got > 0);
    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(!strcmp(reply, "FA00010136000"));
    rig_stream_close(rig, rx);
    rig_close(rig); rig_cleanup(rig);
    rig_set_debug_callback(previous, NULL);
    test_debug_init();
    stop(&m);
    TEST_CHECK(m.keys == 2 && m.unkeys >= 2 && m.tx == 0 && m.connections == 1);
}

static void test_clocked_halt_restart_discards_old_audio(void)
{
    check_clocked_halt_restart_discards_old_audio(0);
    check_clocked_halt_restart_discards_old_audio(100);
    check_clocked_halt_restart_discards_old_audio(200);
}

static void test_tx_pacing_recovery(void)
{
    for (int scenario = 0; scenario < 8; ++scenario)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        struct pacing_fixture fixture = {0};
        pthread_mutex_init(&fixture.lock, NULL);
        rig_set_debug(RIG_DEBUG_VERBOSE);
        vprintf_cb_t previous = rig_set_debug_callback(stall_cat_send, &fixture);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_tx_stall_ms"),
                                 "500") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL, *tx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        TEST_ASSERT(open_stream(rig, 1, 12000, 2, 48000, &tx) == RIG_OK);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        pthread_mutex_lock(&m.lock);
        m.hold_ptt_reply = scenario == 1 || scenario == 2 || scenario >= 5;
        m.refuse_rx = scenario == 3;
        m.invalid_recovery_ptt = scenario == 4;
        pthread_mutex_unlock(&m.lock);
        int16_t pcm[24000] = {1, 1};
        size_t wrote = 0;
        TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                    NULL) == RIG_OK);
        TEST_CHECK(wrote == sizeof(pcm));

        for (int i = 0; i < 100 && captured(&m) < 960; ++i) { usleep(1000); }

        TEST_CHECK(captured(&m) >= 960);
        pthread_mutex_lock(&fixture.lock);
        fixture.enabled = 1;
        pthread_mutex_unlock(&fixture.lock);
        char reply[32];
        TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
        TEST_CHECK(!strcmp(reply, "FA00010136000"));
        TEST_CHECK(rig_stream_write(rig, tx, pcm, 8, &wrote, 0, NULL) < 0
                   && wrote == 0);
        TEST_CHECK(rig_stream_drain(rig, tx, 0) < 0);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) < 0);

        if (scenario == 1 || scenario == 2 || scenario >= 6)
        {
            int waiting = 0;

            for (int i = 0; i < 100 && !waiting; ++i)
            {
                pthread_mutex_lock(&m.lock);
                waiting = m.waiting_ptt_reply;
                pthread_mutex_unlock(&m.lock);

                if (!waiting) { usleep(1000); }
            }

            TEST_CHECK(waiting);
            rig_stream_t *extra = NULL;
            TEST_CHECK(open_stream(rig, 1, 12000, 2, 960, &extra) < 0);
            fixture.rig = rig; fixture.tx = tx; fixture.close_stream = scenario != 2;
            pthread_t thread;
            TEST_ASSERT(pthread_create(&thread, NULL, join_pacing_recovery, &fixture) == 0);
            usleep(30000);
            pthread_mutex_lock(&fixture.lock);
            TEST_CHECK(!fixture.done);
            pthread_mutex_unlock(&fixture.lock);
            pthread_mutex_lock(&m.lock);

            if (scenario != 7)
            {
                m.hold_ptt_reply = 0;
                cat(&m, scenario == 6 ? "TQ2;" : "TQ0;");
            }

            pthread_mutex_unlock(&m.lock);
            pthread_join(thread, NULL);
            TEST_CHECK(fixture.result == (scenario == 6 ? -RIG_EPROTO :
                                          scenario == 7 ? -RIG_ETIMEOUT : RIG_OK));

            if (fixture.close_stream) { tx = NULL; }
        }

        int rc = k4_network_query_fresh(rig, "FA", reply, sizeof(reply));

        if (scenario < 3)
        {
            TEST_CHECK(rc == RIG_OK && !strcmp(reply, "FA00010136000"));
            inject_audio(&m, 1);
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, pcm, 8, &got, 1000, NULL) == RIG_OK
                       && got == 8);

            if (tx) { TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK); }

            TEST_CHECK(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
            TEST_CHECK(rig_stream_write(rig, tx, pcm, 8, &wrote, 0, NULL) < 0
                       && wrote == 0);
            TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        }
        else if (scenario == 4 || scenario == 6)
        {
            TEST_CHECK(rc == -RIG_EPROTO);

            if (tx) { TEST_CHECK(rig_stream_close(rig, tx) < 0); }
        }
        else
        {
            int64_t recovery_observation = test_now_ms() + 500;

            while (rc == -RIG_ETIMEOUT && test_now_ms() < recovery_observation)
            {
                usleep(1000);
                rc = k4_network_query_fresh(rig, "FA", reply, sizeof(reply));
            }

            TEST_CHECK(rc == RIG_OK && !strcmp(reply, "FA00010136000"));
            TEST_MSG("unconfirmed recovery scenario=%d CAT result=%d", scenario, rc);
            inject_audio(&m, 1);
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, pcm, 8, &got, 1000, NULL) == RIG_OK
                       && got == 8);

            if (tx) { TEST_CHECK(rig_stream_close(rig, tx) == -RIG_ETIMEOUT); }

            pthread_mutex_lock(&m.lock);
            m.refuse_rx = 0;
            m.hold_ptt_reply = 0;
            pthread_mutex_unlock(&m.lock);
            TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
            TEST_CHECK(k4_network_query_fresh(rig, "TQX", reply, sizeof(reply)) == RIG_OK);
            TEST_CHECK(!strcmp(reply, "TQ0"));
        }

        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        rig_set_debug_callback(previous, NULL);
        test_debug_init();
        stop(&m);
        TEST_CHECK(fixture.stalled && m.keys == 1 && m.unkeys >= 1
                   && m.audio_after_unkey == 0);
        pthread_mutex_destroy(&fixture.lock);
    }
}

static void test_tls_disconnect_with_default_sigpipe(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    void (*previous)(int) = signal(SIGPIPE, SIG_DFL);
    TEST_ASSERT(previous != SIG_ERR);
    m.stop = 1;
    shutdown(m.client, SHUT_RDWR);
    shutdown(m.listener, SHUT_RDWR);
    pthread_mutex_unlock(&m.lock);
    int16_t pcm[480] = {1, 1};
    size_t wrote = 0;
    int rc = RIG_OK;
    int64_t deadline = test_now_ms() + 1000;

    do
    {
        rc = rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL);

        if (rc >= 0) { usleep(1000); }
    }
    while (rc >= 0 && test_now_ms() < deadline);

    TEST_CHECK(rc < 0 && wrote == 0);
    TEST_CHECK(rig_stream_close(rig, tx) < 0);
    rig_close(rig);
    signal(SIGPIPE, previous);
    rig_cleanup(rig);
    stop(&m);
}

static void test_malformed_frame_revokes_active_tx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 960, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    const unsigned char payload[] = {1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 0};
    unsigned char wire[64];
    size_t n = frame(wire, payload, sizeof(payload));
    wire[n - 1] ^= 1;
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(send_all(m.client, wire, n) == 0);
    pthread_mutex_unlock(&m.lock);
    int16_t pcm[4];
    size_t got = 0;
    int ret = rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000, NULL);
    TEST_CHECK(ret < 0 && ret != -RIG_ETIMEOUT && got == 0);
    int unkeyed = 0;

    for (int i = 0; i < 100 && !unkeyed; ++i)
    {
        pthread_mutex_lock(&m.lock);
        unkeyed = m.unkeys > 0 && m.tx == 0;
        pthread_mutex_unlock(&m.lock);

        if (!unkeyed) { usleep(10000); }
    }

    TEST_CHECK(unkeyed);
    size_t wrote = 99;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    TEST_CHECK(rig_stream_close(rig, tx) == -RIG_EPROTO);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.tx == 0 && m.audio_frames == 0);
}

static void test_malformed_frames_fail_stream(void)
{
    for (int fault = 0; fault < 4; ++fault)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        unsigned char payload[] = {1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 0};
        unsigned char wire[64];
        size_t n = frame(wire, payload, sizeof(payload));

        if (fault == 0) { wire[n - 1] ^= 1; }

        if (fault == 1) { wire[4] = 0x7f; }

        if (fault == 2) { wire[12] = 2; }

        if (fault == 3) { wire[14] = 1; }

        pthread_mutex_lock(&m.lock);
        TEST_CHECK(send_all(m.client, wire, n) == 0);
        pthread_mutex_unlock(&m.lock);
        int16_t audio[4];
        size_t got = 0;
        int ret = rig_stream_read(rig, rx, audio, sizeof(audio), &got, 1000, NULL);
        TEST_CHECK(ret < 0 && ret != -RIG_ETIMEOUT);
        TEST_CHECK(got == 0);
        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.keys == 0 && m.audio_frames == 0);
    }
}

static void test_coalesced_frames_disconnect_and_reopen(void)
{
    struct radio first;
    TEST_ASSERT(start(&first) == 0);
    RIG *rig = configure(&first, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL, *tx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 0, &tx) == RIG_OK);
    const unsigned char state[] = {0, 0, 0, 'F', 'A', '0', '0', '0', '1', '0', '1', '3', '6', '0', '0', '0', ';'};
    const unsigned char samples[] = {1, 1, 0, 1, 1, 0, 0, 0x34, 0x12, 0x78, 0x56};
    unsigned char wire[128];
    size_t n = frame(wire, state, sizeof(state));
    n += frame(wire + n, samples, sizeof(samples));
    n += frame(wire + n, samples, sizeof(samples));
    pthread_mutex_lock(&first.lock);
    TEST_CHECK(send_all(first.client, wire, n) == 0);
    pthread_mutex_unlock(&first.lock);
    int16_t pcm[2] = {0};
    size_t got = 0, total = 0;

    while (total < sizeof(pcm))
    {
        int ret = rig_stream_read(rig, rx, (unsigned char *)pcm + total,
                                  sizeof(pcm) - total, &got, 1000, NULL);
        TEST_CHECK(ret == RIG_OK);

        if (ret != RIG_OK || !got) { break; }

        total += got;
    }

    TEST_CHECK(total == sizeof(pcm) && pcm[0] == 0x1234 && pcm[1] == 0x1234);
    pthread_mutex_lock(&first.lock);
    shutdown(first.client, SHUT_RDWR);
    pthread_mutex_unlock(&first.lock);
    int ret = rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000, NULL);
    TEST_CHECK(ret < 0 && ret != -RIG_ETIMEOUT && got == 0);
    size_t wrote = 77;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    TEST_CHECK(rig_stream_close(rig, tx) < 0);
    rig_stream_close(rig, rx);
    rig_close(rig);
    stop(&first);
    TEST_CHECK(first.keys == 0 && first.audio_frames == 0);

    struct radio second;
    TEST_ASSERT(start(&second) == 0);
    char address[64];
    snprintf(address, sizeof(address), "127.0.0.1:%d", second.port);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"),
                            address) == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                            second.password_path) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 0, &tx) == RIG_OK);
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 20,
                               NULL) == -RIG_ETIMEOUT);
    TEST_CHECK(got == 0);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    inject_audio(&second, 1);
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(pcm) && pcm[0] == -32768 && pcm[1] == -1);
    rig_stream_close(rig, tx);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&second);
    TEST_CHECK(second.keys == 0 && second.audio_frames == 0);
}

#ifdef HAVE_SAMPLERATE
static void test_converted_abort_discards_pending_audio(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 48000, 1, 960, &tx) == RIG_OK);
    int16_t pcm[24000];

    for (size_t i = 0; i < 24000; ++i) { pcm[i] = 5000; }

    size_t wrote = 9;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0,
                                NULL) == RIG_OK);
    TEST_CHECK(wrote > 0 && wrote < sizeof(pcm) && wrote % 2 == 0);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    size_t stopped_at = captured(&m);
    TEST_CHECK(rig_stream_drain(rig, tx, 20) < 0);
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 0, NULL) < 0);
    TEST_CHECK(wrote == 0);
    rig_stream_close(rig, tx);
    TEST_ASSERT(open_stream(rig, 1, 48000, 1, 960, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    usleep(100000);
    TEST_CHECK(captured(&m) == stopped_at);
    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 2 && m.unkeys >= 2 && m.tx == 0);
    TEST_MSG("keys=%d unkeys=%d tx=%d", m.keys, m.unkeys, m.tx);
}

static void test_finite_converted_tx(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 48000, 1, 960, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    int16_t pcm[48000];

    for (size_t i = 0; i < 48000; ++i)
    {
        pcm[i] = (int16_t)((i < 12000 ? 10000 : 1000) * sin(2 * 3.141592653589793 * 1000
            * i / 48000));
    }

    unsigned char lost[12000] = {0};
    size_t total = 0;

    while (total < sizeof(pcm))
    {
        size_t wrote = 0;
        /* Service the finite write-event queue between input blocks. A block
         * spans five 20 ms native packets, less than the event queue depth. */
        size_t chunk = sizeof(pcm) - total;
        if (chunk > 4800 * sizeof(pcm[0])) { chunk = 4800 * sizeof(pcm[0]); }
        int ret = rig_stream_write(rig, tx, (unsigned char *)pcm + total,
                                   chunk, &wrote, 1000, NULL);
        TEST_CHECK(ret == RIG_OK);

        if (ret != RIG_OK || !wrote) { break; }

        total += wrote;
        collect_tx_losses(rig, tx, lost, sizeof(lost));
    }

    TEST_CHECK(total == sizeof(pcm));
    finish_pcm_capture(rig, tx, &m, lost, sizeof(lost));
    size_t offset = 0;
    size_t checked[2] = {0};
    /* At 12 kHz each 1 kHz period contains 12 native frames. Compare only
     * whole periods outside the resampler's startup and amplitude transitions. */
    for (size_t start = 0; start < sizeof(lost); start += 12)
    {
        double sum = 0;
        unsigned received = 0;
        for (size_t i = start; i < start + 12; ++i)
        {
            if (lost[i]) { continue; }
            TEST_CHECK(m.capture[offset] == m.capture[offset + 2]
                       && m.capture[offset + 1] == m.capture[offset + 3]);
            int16_t sample = (int16_t)(m.capture[offset] | ((unsigned)m.capture[offset + 1] << 8));
            sum += (double)sample * sample;
            offset += 4;
            ++received;
        }
        int quiet = start >= 3000;
        if (received != 12 || start < 240 || (start >= 2760 && start < 3240)
                || start >= sizeof(lost) - 240) { continue; }
        double rms = sqrt(sum / 12);
        double expected = (quiet ? 1000.0 : 10000.0) / sqrt(2.0);
        TEST_CHECK(fabs(rms / expected - 1.0) < 0.03);
        TEST_MSG("native PCM period at %zu RMS %.3f, expected %.3f", start, rms, expected);
        ++checked[quiet];
    }
    TEST_CHECK(checked[0] > 0 && checked[1] > 0);
    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && m.tx == 0);
    TEST_MSG("keys=%d unkeys=%d tx=%d", m.keys, m.unkeys, m.tx);
}

static void test_converted_tx_eob_flushes_resampler_tail(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 48000, 1, 960, &tx) == RIG_OK);
    TEST_ASSERT(rig_stream_pause(rig, tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);

    /* One wire packet fits in the paused sender's ring, including the filter tail. */
    enum { NATIVE_FRAMES = 200, APP_FRAMES = 4 * NATIVE_FRAMES };
    int16_t pcm[APP_FRAMES];

    for (size_t i = 0; i < APP_FRAMES; ++i) { pcm[i] = 8000; }

    size_t wrote = 0;
    size_t prefix = sizeof(pcm) - sizeof(pcm[0]);
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, prefix, &wrote, 0, NULL) == RIG_OK);
    TEST_ASSERT(wrote == prefix);

    struct rig_stream_write_info eob = { .flags = RIG_STREAM_TIME_FLAG_EOB };
    TEST_ASSERT(rig_stream_write(rig, tx, &pcm[APP_FRAMES - 1], sizeof(pcm[0]),
                                 &wrote, 0, &eob) == RIG_OK);
    TEST_ASSERT(wrote == sizeof(pcm[0]));
    TEST_CHECK(rig_stream_get_samples_written(tx) == NATIVE_FRAMES);

    TEST_ASSERT(rig_stream_resume(rig, tx) == RIG_OK);
    await_capture(&m, NATIVE_FRAMES * 2 * sizeof(int16_t));
    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.audio_frames == 1 && m.keys == 1 && m.unkeys >= 1 && m.tx == 0);
}
#endif

static void test_net_password_auth_and_conflict(void)
{
    /* Conflict: both net_password and k4_password_file set. */
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "net_password"),
                                "tester") == RIG_OK);
        TEST_CHECK(rig_open(rig) == -RIG_ECONF);
        rig_cleanup(rig);
        stop(&m);
        TEST_CHECK(m.connections == 0);
    }

    /* TLS-PSK and plaintext SHA-384 via net_password without a password file. */
    for (int tls = 0; tls <= 1; ++tls)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = tls;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                                "") == RIG_OK);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "net_password"),
                                "tester") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        char password[128] = "";
        TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "net_password"),
                                 password, sizeof(password)) == -RIG_ENAVAIL);
        TEST_CHECK(password[0] == '\0');
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
        char reply[32];
        TEST_CHECK(k4_network_transaction(rig, "SM", reply, sizeof(reply)) == RIG_OK);
        int16_t pcm[4];
        size_t got = 0;
        TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 1000,
                                   NULL) == RIG_OK);
        TEST_CHECK(got == sizeof(pcm) && pcm[0] == -32768 && pcm[2] == 1234);
        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
    }
}

static void put_le32(unsigned char *dst, int32_t value)
{
    uint32_t u = (uint32_t)value;
    dst[0] = (unsigned char)u;
    dst[1] = (unsigned char)(u >> 8);
    dst[2] = (unsigned char)(u >> 16);
    dst[3] = (unsigned char)(u >> 24);
}

static int32_t get_le32(const unsigned char *src)
{
    uint32_t u = (uint32_t)src[0] | ((uint32_t)src[1] << 8)
                 | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
    return (int32_t)u;
}

static int send_em0_samples(struct radio *m, int version, const int32_t *left,
                            const int32_t *right, unsigned samples)
{
    unsigned char payload[7 + 240 * 8] = {1, 1, 0, 0, 0, 0, 0};
    size_t h = version == 0 ? 6 : 7;

    if (!samples || samples > 240) { return -1; }

    payload[1] = (unsigned char)version;
    payload[2] = m->rx_sequence++;
    payload[3] = 0;
    payload[4] = (unsigned char)samples;
    payload[5] = (unsigned char)(samples >> 8);

    for (unsigned i = 0; i < samples; ++i)
    {
        put_le32(payload + h + i * 8, left[i]);
        put_le32(payload + h + i * 8 + 4, right[i]);
    }

    return send_payload(m, payload, h + samples * 8);
}

static void test_em0_rx_decodes_24bit_s32le(void)
{
    const int32_t left[4] = {0, 8388607, -8388608, 1000 * 256};
    const int32_t right[4] = {4194304, -4194304, 2000 * 256, -1};

    for (int receiver = 0; receiver <= 1; ++receiver)
    {
        for (int version = 0; version <= 1; ++version)
        {
            struct radio m;
            TEST_ASSERT(start(&m) == 0);
            m.tls = 1;
            RIG *rig = configure(&m, receiver ? "Sub" : "Main");
            TEST_ASSERT(rig != NULL);
            TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                    "em0") == RIG_OK);
            TEST_ASSERT(rig_open(rig) == RIG_OK);
            rig_stream_t *rx = NULL;
            TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_F32, 12000,
                                        1, 0, &rx) == RIG_OK);
            pthread_mutex_lock(&m.lock);
            TEST_CHECK(send_em0_samples(&m, version, left, right, 4) == 0);
            pthread_mutex_unlock(&m.lock);
            float out[4] = {0};
            size_t got = 0;
            TEST_CHECK(rig_stream_read(rig, rx, out, sizeof(out), &got, 1000,
                                       NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(out));
            const int32_t *expected_src = receiver ? right : left;

            for (int i = 0; i < 4; ++i)
            {
                float expected = (float)expected_src[i] / 8388608.0f;
                TEST_CHECK(fabsf(out[i] - expected) < 1e-7f);
            }

            if (!receiver)
            {
                /* Exact 256x normalization parity with EM1 1000 / 32768.0f. */
                TEST_CHECK(fabsf(out[3] - (1000.0f / 32768.0f)) < 1e-7f);
            }

            rig_stream_close(rig, rx);
            rig_close(rig);
            rig_cleanup(rig);
            stop(&m);
        }
    }
}

static void test_em0_tx_encodes_24bit_s32le_clamped(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em0") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 1, RIG_STREAM_FORMAT_PCM_F32, 12000, 2,
                                0, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    float pcm[8] = {0.0f, 0.5f, -0.5f, 1.5f, -2.0f, NAN, 1.0f, -1.0f};
    size_t wrote = 0;
    TEST_CHECK(rig_stream_write(rig, tx, pcm, sizeof(pcm), &wrote, 1000,
                                NULL) == RIG_OK);
    TEST_CHECK(wrote == sizeof(pcm));
    TEST_CHECK(rig_stream_drain(rig, tx, 2000) == RIG_OK);
    await_capture(&m, 4 * 8);
    int32_t expected[8] = {0, 4194304, -4194304, 8388607, -8388608, 0, 8388607, -8388607};

    for (int i = 0; i < 8; ++i)
    {
        int32_t got = get_le32(m.capture + i * 4);
        TEST_CHECK(abs(got - expected[i]) <= 1);
        TEST_MSG("sample %d got=%d expected=%d", i, (int)got, (int)expected[i]);
    }

    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_em0_and_em1_mismatch_rejected(void)
{
    /* Invalid k4_audio_format option is rejected. */
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                "invalid") == -RIG_EINVAL);
        char val[32] = "";
        TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_audio_format"),
                                 val, sizeof(val)) == RIG_OK);
        TEST_CHECK(strcmp(val, "em1") == 0);
        rig_cleanup(rig);
        stop(&m);
    }

    /* Radio reporting wrong EM reply fails rig_open with -RIG_EPROTO. */
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.force_em_reply = 1;
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                "em0") == RIG_OK);
        TEST_CHECK(rig_open(rig) == -RIG_EPROTO);
        rig_cleanup(rig);
        stop(&m);
    }

    /* Session caps match active encode mode, and mismatched wire packet fails RX. */
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        RIG *rig = configure(&m, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                "em0") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        const struct rig_stream_caps *caps = rig_stream_caps_at(rig, 0);
        TEST_ASSERT(caps != NULL);
        TEST_CHECK((caps->formats & RIG_STREAM_FORMAT_PCM_F32) != 0);
        caps = rig_stream_caps_at(rig, 1);
        TEST_ASSERT(caps != NULL);
        TEST_CHECK((caps->formats & RIG_STREAM_FORMAT_PCM_F32) != 0);
        struct rig_stream fake = {0};
        fake.type = RIG_STREAM_TYPE_AUDIO_RX;
        fake.backend_config.format = RIG_STREAM_FORMAT_PCM_S16;
        fake.backend_config.sample_rate = 12000;
        fake.backend_config.channels = 1;
        TEST_CHECK(rig->caps->stream_open(rig, &fake) == -RIG_EINVAL);
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                    0, &rx) == RIG_OK);
        TEST_CHECK(rx->backend_config.format == RIG_STREAM_FORMAT_PCM_F32);
        TEST_CHECK(rx->conversions == 0);
        inject_audio(&m, 1); /* Injects EM1 into EM0 session. */
        float out[4];
        size_t got = 0;
        int rc = rig_stream_read(rig, rx, out, sizeof(out), &got, 1000, NULL);
        TEST_CHECK(rc != RIG_OK);
        rig_stream_close(rig, rx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
    }
}

static void test_startup_em_readback(void)
{
    for (int udp = 0; udp <= 1; ++udp)
    {
        for (int mismatch = 0; mismatch <= 1; ++mismatch)
        {
            struct radio m;
            TEST_ASSERT(start_mode(&m, udp, 0) == 0);
            m.tls = 1;
            m.prefix_em_report = 1;
            m.isolated_em_snapshot = udp && mismatch;

            if (mismatch) { m.force_em_reply = 1; }

            if (udp && !mismatch)
            {
                m.drop_first_em_set = 1;
                m.drop_em_query = 2;
            }

            RIG *rig = configure(&m, "Main");
            TEST_ASSERT(rig != NULL);
            TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                     "em0") == RIG_OK);
            int rc = rig_open(rig);

            if (mismatch)
            {
                TEST_CHECK(rc == -RIG_EPROTO || (udp && rc == -RIG_ETIMEOUT));
            }
            else { TEST_CHECK(rc == RIG_OK); }

            if (rc == RIG_OK) { rig_close(rig); }

            rig_cleanup(rig);
            stop(&m);
            TEST_CHECK(m.em_queries >= (udp && !mismatch ? 4 : 1));
            TEST_CHECK(m.encode_mode == 0);
        }
    }
}

#ifdef HAVE_K4_OPUS
static int send_em_opus_packet(struct radio *m, int encode_mode,
                               const unsigned char *opus_data, size_t opus_len,
                               unsigned samples)
{
    unsigned char payload[7 + 2048] = {1, 1, 0, 0, 0, 0, 0};

    if (!opus_len || opus_len > 2048) { return -1; }

    payload[2] = m->rx_sequence++;
    payload[3] = (unsigned char)encode_mode;
    payload[4] = (unsigned char)samples;
    payload[5] = (unsigned char)(samples >> 8);
    memcpy(payload + 7, opus_data, opus_len);
    return send_payload(m, payload, 7 + opus_len);
}

static void await_opus_packets(struct radio *m, int expected_packets)
{
    for (int i = 0; i < 300; ++i)
    {
        pthread_mutex_lock(&m->lock);
        int count = m->opus_packet_count;
        pthread_mutex_unlock(&m->lock);

        if (count >= expected_packets) { break; }

        usleep(10000);
    }

    pthread_mutex_lock(&m->lock);
    int count = m->opus_packet_count;
    pthread_mutex_unlock(&m->lock);
    TEST_CHECK(count == expected_packets);
    TEST_MSG("opus_packet_count=%d expected=%d", count, expected_packets);
}

static int write_opus_continuous_burst(RIG *rig, rig_stream_t *tx)
{
    const size_t first = 100;
    const size_t full = (OPUS_BURST_PACKETS - 1) * 240;
    int16_t pcm[(OPUS_BURST_PACKETS - 1) * 240 + OPUS_BURST_TAIL][2] = {0};

    for (size_t i = 0; i < OPUS_BURST_TAIL; ++i)
    {
        int16_t value = (int16_t)(20000.0 * sin(2 * 3.141592653589793 * i / 20.0));
        pcm[full + i][0] = value;
        pcm[full + i][1] = value;
    }

    size_t written = 0;
    if (!TEST_CHECK(rig_stream_write(rig, tx, pcm, first * sizeof(pcm[0]),
                                     &written, 1000, NULL) == RIG_OK)
            || !TEST_CHECK(written == first * sizeof(pcm[0])))
    {
        return 0;
    }

    struct rig_stream_write_info eob = {.flags = RIG_STREAM_TIME_FLAG_EOB};
    size_t remaining = sizeof(pcm) - written;

    if (rig->caps->rig_model == RIG_MODEL_NETRIGCTL
            && !TEST_CHECK((size_t)rig_stream_get_max_payload(tx) < remaining))
    {
        return 0;
    }

    return TEST_CHECK(rig_stream_write(rig, tx, pcm + first, remaining,
                                        &written, 1000, &eob) == RIG_OK)
           && TEST_CHECK(written == remaining);
}

static void check_opus_burst_tail(const struct radio *m)
{
    TEST_ASSERT(m->opus_packet_count == OPUS_BURST_PACKETS);
    int err;
    OpusDecoder *decoder = opus_decoder_create(12000, 2, &err);
    TEST_ASSERT(decoder && err == OPUS_OK);
    size_t offset = 0;

    for (int packet = 0; packet < OPUS_BURST_PACKETS; ++packet)
    {
        opus_int32 len = (opus_int32)m->opus_packet_lens[packet];
        int16_t decoded[240 * 2] = {0};
        TEST_CHECK(opus_decode(decoder, m->capture + offset, len, decoded, 240, 0)
                   == 240);
        offset += (size_t)len;

        /* The first three packets are silent. The tone only exists in the
         * final 120 input samples, before the encoder pads the frame. */
        int peak = 0;

        for (size_t i = 0; i < sizeof(decoded) / sizeof(decoded[0]); ++i)
        {
            int amplitude = abs(decoded[i]);
            if (amplitude > peak) { peak = amplitude; }
        }

        TEST_CHECK(packet == OPUS_BURST_PACKETS - 1 ? peak > 1000 : peak < 500);
        TEST_MSG("Opus packet %d peak %d", packet, peak);
    }

    opus_decoder_destroy(decoder);
}

static void test_opus_tx_continuous_burst(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                             "em2") == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "net_tx_lead_ms"),
                             "100") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream(rig, 1, 12000, 2, 4096, &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(write_opus_continuous_burst(rig, tx));
    await_opus_packets(&m, OPUS_BURST_PACKETS);
    TEST_CHECK(stream_drain_passive(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.keys == 1 && m.unkeys >= 1 && !m.audio_after_unkey);
    check_opus_burst_tail(&m);
}

static void test_opus_tx_burst_boundaries(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                             "em2") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 1, RIG_STREAM_FORMAT_PCM_S16, 12000, 2, 4096,
                                &tx) == RIG_OK);
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    int16_t pcm[240 * 2] = {0};
    size_t wrote = 0;

    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 400, &wrote, 1000, NULL) == RIG_OK
                && wrote == 400);
    TEST_CHECK(stream_drain_passive(rig, tx, 40) == -RIG_ETIMEOUT);
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 560, &wrote, 1000, NULL) == RIG_OK
                && wrote == 560);
    TEST_ASSERT(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    await_opus_packets(&m, 1);

    /* The first EOB is a zero-length write. These two bursts together fit
     * one Opus frame, but each must produce its own complete packet. */
    struct rig_stream_write_info end = { .flags = RIG_STREAM_TIME_FLAG_EOB };
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 400, &wrote, 1000, NULL) == RIG_OK
                && wrote == 400);
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 0, &wrote, 1000, &end) == RIG_OK
                && wrote == 0);
    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 560, &wrote, 1000, &end) == RIG_OK
                && wrote == 560);
    await_opus_packets(&m, 3);

    TEST_ASSERT(rig_stream_write(rig, tx, pcm, 400, &wrote, 1000, NULL) == RIG_OK
                && wrote == 400);
    int rc = rig_stream_drain(rig, tx, 0);
    TEST_CHECK(rc == -RIG_ETIMEOUT);
    await_opus_packets(&m, 4);
    TEST_CHECK(rig_stream_drain(rig, tx, 0) == RIG_OK);

    for (int i = 0; i < RIG_STREAM_TX_TARGET_DEPTH + 2; ++i)
    {
        TEST_ASSERT(rig_stream_write(rig, tx, pcm, 24, &wrote, 1000, &end) == RIG_OK
                    && wrote == 24);
    }

    await_opus_packets(&m, 4 + RIG_STREAM_TX_TARGET_DEPTH + 2);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_close(rig); rig_cleanup(rig); stop(&m);
}

/* Give each codec packet its own burst so worker scheduling cannot expire the
 * next packet while the test is checking encoded content. */
static void write_opus_bursts(struct radio *m, RIG *rig, rig_stream_t *tx,
                              const void *pcm, size_t size, size_t packet_bytes)
{
    const unsigned char *data = pcm;
    int packets = 0;

    while (size)
    {
        size_t bytes = size < packet_bytes ? size : packet_bytes;
        size_t wrote = 0;
        TEST_ASSERT(rig_stream_write(rig, tx, data, bytes, &wrote, 1000, NULL) == RIG_OK
                    && wrote == bytes);
        TEST_ASSERT(rig_stream_drain(rig, tx, 2000) == RIG_OK);
        await_opus_packets(m, ++packets);
        data += bytes;
        size -= bytes;
    }
}

static void test_opus_em2_rx_tx_roundtrip(void)
{
    for (int receiver = 0; receiver <= 1; ++receiver)
    {
        struct radio m;
        TEST_ASSERT(start(&m) == 0);
        m.tls = 1;
        RIG *rig = configure(&m, receiver ? "Sub" : "Main");
        TEST_ASSERT(rig != NULL);
        TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                                "em2") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);

        /* RX: encode stereo 12 kHz (L=1000 Hz, R=silence/small) with Opus. */
        rig_stream_t *rx = NULL;
        TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_S16, 12000,
                                    1, 0, &rx) == RIG_OK);
        int err = 0;
        OpusEncoder *enc = opus_encoder_create(12000, 2, OPUS_APPLICATION_VOIP, &err);
        TEST_ASSERT(enc != NULL && err == OPUS_OK);
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));

        for (int f = 0; f < 10; ++f)
        {
            int16_t stereo[240 * 2];

            for (int i = 0; i < 240; ++i)
            {
                double t = (double)(f * 240 + i) / 12000.0;
                stereo[i * 2] = (int16_t)(16000.0 * sin(2 * 3.141592653589793 * 1000.0 * t));
                stereo[i * 2 + 1] = (int16_t)(2000.0 * sin(2 * 3.141592653589793 * 1800.0 * t));
            }

            unsigned char pkt[512];
            int plen = opus_encode(enc, stereo, 240, pkt, sizeof(pkt));
            TEST_ASSERT(plen > 0);
            pthread_mutex_lock(&m.lock);
            TEST_CHECK(send_em_opus_packet(&m, 2, pkt, (size_t)plen, 240) == 0);
            pthread_mutex_unlock(&m.lock);
        }

        opus_encoder_destroy(enc);

        int16_t rx_buf[240 * 10];
        size_t rx_total = 0;

        while (rx_total < sizeof(rx_buf))
        {
            size_t got = 0;
            int rc = rig_stream_read(rig, rx, (unsigned char *)rx_buf + rx_total,
                                     sizeof(rx_buf) - rx_total, &got, 1000, NULL);
            TEST_ASSERT(rc == RIG_OK);
            rx_total += got;
        }

        double energy = 0.0;

        for (int i = 240 * 3; i < 240 * 10; ++i)
        {
            double v = rx_buf[i];
            energy += v * v;
        }

        double rms = sqrt(energy / (240.0 * 7.0));

        if (!receiver) { TEST_CHECK(rms > 8000.0); }
        else { TEST_CHECK(rms > 500.0 && rms < 3000.0); }

        rig_stream_close(rig, rx);

        /* The final 100-sample burst needs drain to pad its Opus packet. */
        rig_stream_t *tx = NULL;
        TEST_ASSERT(open_stream_fmt(rig, 1, RIG_STREAM_FORMAT_PCM_S16, 12000,
                                    2, 0, &tx) == RIG_OK);
        TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
        int16_t tx_pcm[580 * 2];

        for (int i = 0; i < 580; ++i)
        {
            double t = (double)i / 12000.0;
            int16_t s = (int16_t)(14000.0 * sin(2 * 3.141592653589793 * 1200.0 * t));
            tx_pcm[i * 2] = s;
            tx_pcm[i * 2 + 1] = s;
        }

        write_opus_bursts(&m, rig, tx, tx_pcm, sizeof(tx_pcm), 240 * 2 * sizeof(*tx_pcm));

        OpusDecoder *dec = opus_decoder_create(12000, 2, &err);
        TEST_ASSERT(dec != NULL && err == OPUS_OK);
        size_t off = 0;
        double tx_energy = 0.0;

        for (int p = 0; p < m.opus_packet_count; ++p)
        {
            size_t plen = m.opus_packet_lens[p];
            int16_t out[240 * 2];
            int dec_n = opus_decode(dec, m.capture + off, (opus_int32)plen,
                                    out, 240, 0);
            TEST_CHECK(dec_n == 240);

            for (int i = 0; i < dec_n * 2; ++i) { tx_energy += (double)out[i] * out[i]; }

            off += plen;
        }

        TEST_CHECK(sqrt(tx_energy / (3.0 * 240.0 * 2.0)) > 3000.0);
        opus_decoder_destroy(dec);

        rig_stream_close(rig, tx);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&m);
    }
}

static void test_opus_em3_float_rx_tx_roundtrip(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em3") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                0, &rx) == RIG_OK);
    TEST_CHECK(rx->conversions == 0);
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(12000, 2, OPUS_APPLICATION_VOIP, &err);
    TEST_ASSERT(enc != NULL && err == OPUS_OK);

    for (int f = 0; f < 8; ++f)
    {
        float stereo[240 * 2];

        for (int i = 0; i < 240; ++i)
        {
            double t = (double)(f * 240 + i) / 12000.0;
            stereo[i * 2] = (float)(0.5 * sin(2 * 3.141592653589793 * 1000.0 * t));
            stereo[i * 2 + 1] = 0.0f;
        }

        unsigned char pkt[512];
        int plen = opus_encode_float(enc, stereo, 240, pkt, sizeof(pkt));
        TEST_ASSERT(plen > 0);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(send_em_opus_packet(&m, 3, pkt, (size_t)plen, 240) == 0);
        pthread_mutex_unlock(&m.lock);
    }

    opus_encoder_destroy(enc);

    float rx_buf[240 * 8];
    size_t rx_total = 0;

    while (rx_total < sizeof(rx_buf))
    {
        size_t got = 0;
        TEST_ASSERT(rig_stream_read(rig, rx, (unsigned char *)rx_buf + rx_total,
                                    sizeof(rx_buf) - rx_total, &got, 1000, NULL) == RIG_OK);
        rx_total += got;
    }

    double energy = 0.0;

    for (int i = 240 * 2; i < 240 * 8; ++i) { energy += (double)rx_buf[i] * rx_buf[i]; }

    TEST_CHECK(sqrt(energy / (240.0 * 6.0)) > 0.25);
    rig_stream_close(rig, rx);

    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 1, RIG_STREAM_FORMAT_PCM_F32, 12000, 2,
                                0, &tx) == RIG_OK);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    float tx_pcm[240 * 4 * 2];

    for (int i = 0; i < 240 * 4; ++i)
    {
        float s = (float)(0.45 * sin(2 * 3.141592653589793 * 1000.0 * i / 12000.0));
        tx_pcm[i * 2] = s;
        tx_pcm[i * 2 + 1] = s;
    }

    write_opus_bursts(&m, rig, tx, tx_pcm, sizeof(tx_pcm), 240 * 2 * sizeof(*tx_pcm));

    OpusDecoder *dec = opus_decoder_create(12000, 2, &err);
    TEST_ASSERT(dec != NULL && err == OPUS_OK);
    size_t off = 0;
    double tx_energy = 0.0;

    for (int p = 0; p < m.opus_packet_count; ++p)
    {
        size_t plen = m.opus_packet_lens[p];
        float out[240 * 2];
        int dec_n = opus_decode_float(dec, m.capture + off, (opus_int32)plen,
                                      out, 240, 0);
        TEST_CHECK(dec_n == 240);

        for (int i = 0; i < dec_n * 2; ++i) { tx_energy += (double)out[i] * out[i]; }

        off += plen;
    }

    TEST_CHECK(sqrt(tx_energy / (4.0 * 240.0 * 2.0)) > 0.20);
    opus_decoder_destroy(dec);

    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_opus_tx_mono_and_bitrate_config(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em3") == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_opus_bitrate"),
                            "5999") == -RIG_EINVAL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_opus_bitrate"),
                            "128001") == -RIG_EINVAL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_opus_bitrate"),
                            "48000") == RIG_OK);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_opus_tx_channels"),
                            "3") == -RIG_EINVAL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_opus_tx_channels"),
                            "1") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    const struct rig_stream_caps *tx_caps = rig_stream_caps_at(rig, 1);
    TEST_ASSERT(tx_caps != NULL);
    TEST_CHECK(tx_caps->native_channels[0] == 1 && tx_caps->native_channels[1] == 0);
    TEST_CHECK(tx_caps->native_formats == RIG_STREAM_FORMAT_PCM_F32);

    rig_stream_t *tx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 1, RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                120 * sizeof(float), &tx) == RIG_OK);
    TEST_CHECK(tx->conversions == 0);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    float mono[240 * 3];

    for (int i = 0; i < 240 * 3; ++i)
    { mono[i] = (float)(0.4 * sin(2 * 3.141592653589793 * 1000.0 * i / 12000.0)); }

    write_opus_bursts(&m, rig, tx, mono, sizeof(mono), 240 * sizeof(*mono));

    int err = 0;
    OpusDecoder *dec = opus_decoder_create(12000, 1, &err);
    TEST_ASSERT(dec != NULL && err == OPUS_OK);
    size_t off = 0;

    for (int p = 0; p < m.opus_packet_count; ++p)
    {
        size_t plen = m.opus_packet_lens[p];
        float out[240];
        TEST_CHECK(opus_decode_float(dec, m.capture + off, (opus_int32)plen,
                                     out, 240, 0) == 240);
        off += plen;
    }

    opus_decoder_destroy(dec);
    rig_stream_close(rig, tx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_opus_tcp_backlog(void)
{
    struct k4_opus_backlog backlog = { .packet_ends = {1100, 1124, 1470}, .count = 3 };

    /* Queued CAT bytes after the last packet do not add playout time. */
    uint64_t sent = 1500;
    TEST_CHECK(k4_opus_backlog_ms(&backlog, sent, 401) == 60);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, sent, 400) == 40);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, sent, 376) == 20);

    k4_opus_backlog_push(&backlog, 1600);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, 1600, 131) == 40);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, 1600, 130) == 20);
    TEST_CHECK(k4_opus_backlog_ms(&backlog, 1650, 50) == 0);

    for (size_t i = 0; i < K4_OPUS_BACKLOG_CAP + 5; ++i)
    {
        k4_opus_backlog_push(&backlog, 2000 + i * 100);
    }

    TEST_CHECK(backlog.count == K4_OPUS_BACKLOG_CAP);
    TEST_CHECK(backlog.packet_ends[0] == 2500);
    TEST_CHECK(backlog.packet_ends[K4_OPUS_BACKLOG_CAP - 1] == 2000 + (K4_OPUS_BACKLOG_CAP + 4) * 100);
}
#else
static void test_opus_rejected_when_unbuilt(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em2") == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em3") == -RIG_ENAVAIL);
    rig_cleanup(rig);
    stop(&m);
}
#endif

static void test_dtls_udp_session_cat_and_em1_rx(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(m.dtls_cookie_count >= 1);

    char nodelay[16] = "";
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_tcp_nodelay"),
                             nodelay, sizeof(nodelay)) == -RIG_ENAVAIL);

    char val[16] = "";
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig, "k4_transport"),
                             val, sizeof(val)) == RIG_OK);
    TEST_CHECK(strcmp(val, "udp") == 0);

    freq_t f = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &f) == RIG_OK);
    TEST_CHECK(f == 10136000);

    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(audio_samples(&m, m.rx_sequence++, 4, 4321) == 0);
    pthread_mutex_unlock(&m.lock);
    int16_t rx_pcm[4] = {0};
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, rx_pcm, sizeof(rx_pcm), &got, 1000,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(rx_pcm) && rx_pcm[0] == 4321 && rx_pcm[3] == 4321);
    rig_stream_close(rig, rx);

    TEST_CHECK(rig_stream_caps_count(rig) == 1);
    const struct rig_stream_caps *caps = rig_stream_caps_at(rig, 0);
    TEST_ASSERT(caps != NULL);
    TEST_CHECK(caps->type == RIG_STREAM_TYPE_AUDIO_RX);
    rig_stream_t *tx = NULL;
    TEST_CHECK(open_stream(rig, 1, 12000, 2, 0, &tx) == -RIG_EINVAL);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON_DATA) == -RIG_ENAVAIL);
    pthread_mutex_lock(&m.lock);
    m.tx = 1;
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.unkeys > 0 && m.tx == 0 && m.keys == 0 && m.audio_frames == 0);
}

static void test_dtls_udp_rejects_plaintext(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 0;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_open(rig) == -RIG_ECONF);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.connections == 0);
}

static void test_cat_and_audio_transport_selection(void)
{
    const char *transport[] = {"tcp", "udp"};

    for (int cat_udp = 0; cat_udp <= 1; ++cat_udp)
    {
        for (int choice = 0; choice < 4; ++choice)
        {
            int mixed = choice >= 2;
            int audio_udp = mixed ? !cat_udp : cat_udp;
            struct radio peers[2];
            struct radio *control = &peers[cat_udp];
            struct radio *audio_peer = &peers[audio_udp];
            TEST_ASSERT(start_pair(&peers[0], &peers[1]) == 0);
            peers[0].tls = peers[1].tls = 1;
            control->freq_a = 14074000;
            RIG *rig = configure(control, "Main");
            TEST_ASSERT(rig != NULL);
            hamlib_token_t token = rig_token_lookup(rig, "k4_audio_transport");
            char value[16] = "";
            TEST_ASSERT(rig_get_conf2(rig, token, value, sizeof(value)) == RIG_OK);
            TEST_CHECK(strcmp(value, "same") == 0);

            if (choice)
            {
                TEST_ASSERT(rig_set_conf(rig, token, transport[audio_udp]) == RIG_OK);
                TEST_ASSERT(rig_get_conf2(rig, token, value, sizeof(value)) == RIG_OK);
                TEST_CHECK(strcmp(value, transport[audio_udp]) == 0);
            }

            TEST_ASSERT(rig_open(rig) == RIG_OK);
            TEST_CHECK(rig_stream_caps_count(rig) == (mixed || cat_udp ? 1 : 2));
            const struct rig_stream_caps *rx_caps = rig_stream_caps_at(rig, 0);
            TEST_ASSERT(rx_caps != NULL);
            TEST_CHECK(rx_caps->type == RIG_STREAM_TYPE_AUDIO_RX
                       && rx_caps->native_channels[0] == 1
                       && rx_caps->native_channels[1] == 0);
            if (!mixed && !cat_udp)
            {
                const struct rig_stream_caps *tx_caps = rig_stream_caps_at(rig, 1);
                TEST_ASSERT(tx_caps != NULL);
                TEST_CHECK(tx_caps->type == RIG_STREAM_TYPE_AUDIO_TX
                           && tx_caps->native_channels[0] == 2
                           && tx_caps->native_channels[1] == 0);
            }
            freq_t freq = 0;
            TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK && freq == 14074000);
            rig_stream_t *rx = NULL;
            if (choice == 2)
            {
                pthread_mutex_lock(&peers[0].lock);
                strcpy(peers[0].mix, "B.B");
                pthread_mutex_unlock(&peers[0].lock);
                TEST_CHECK(open_stream(rig, 0, 12000, 1, 0, &rx) == -RIG_ECONF);
                pthread_mutex_lock(&peers[0].lock);
                strcpy(peers[0].mix, "A.B");
                peers[0].sub_off_during_mix = 1;
                pthread_mutex_unlock(&peers[0].lock);
                TEST_CHECK(open_stream(rig, 0, 12000, 1, 0, &rx) == -RIG_ECONF);
                pthread_mutex_lock(&peers[0].lock);
                peers[0].sub_off_during_mix = 0;
                peers[0].sub = 1;
                pthread_mutex_unlock(&peers[0].lock);
                pthread_mutex_lock(&peers[1].lock);
                strcpy(peers[1].mix, "B.B");
                pthread_mutex_unlock(&peers[1].lock);
            }
            TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
            int16_t samples[4] = {0};
            size_t got = 0;

            if (mixed)
            {
                TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14075000)
                           == (cat_udp ? -RIG_ENAVAIL : RIG_OK));
                TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK
                           && freq == (cat_udp ? 14074000 : 14075000));

                char reply[16];
                TEST_ASSERT(k4_network_query_fresh(rig, "SM", reply, sizeof(reply)) == RIG_OK);
                TEST_CHECK(!strcmp(reply, "SM0000"));
                TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                           &got, 0, NULL) == -RIG_ETIMEOUT && got == 0);

                rig_stream_t *tx = NULL;
                TEST_CHECK(rig_stream_caps_count(rig) == 1);
                TEST_CHECK(open_stream(rig, 1, 12000, 2, 0, &tx) < 0);
                int rc = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON);
                TEST_CHECK(rc == (cat_udp ? -RIG_ENAVAIL : RIG_OK));
                TEST_CHECK(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
            }

            inject_audio(audio_peer, 1);
            const int16_t expected[] = {INT16_MIN, -1, 1234, 0};
            TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                       &got, 2000, NULL) == RIG_OK);
            TEST_CHECK(got == sizeof(expected) && !memcmp(samples, expected, sizeof(expected)));
            if (mixed)
            {
                char reply[32];
                if (!cat_udp)
                {
                    pthread_mutex_lock(&control->lock);
                    TEST_CHECK(cat(control, "SB3;") == 0);
                    pthread_mutex_unlock(&control->lock);
                    TEST_ASSERT(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK);
                    inject_audio(audio_peer, 1);
                    TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                               &got, 2000, NULL) == RIG_OK);
                    TEST_CHECK(got == sizeof(expected) && !memcmp(samples, expected, sizeof(expected)));
                }

                struct radio *reporter = &peers[choice - 2];
                pthread_mutex_lock(&reporter->lock);
                strcpy(reporter->mix, "A.B");
                TEST_CHECK(cat(reporter, "MXB.B;MXA.B;") == 0);
                pthread_mutex_unlock(&reporter->lock);
                TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                           &got, 2000, NULL) == -RIG_EIO && got == 0);
                TEST_ASSERT(rig_stream_close(rig, rx) == RIG_OK);
                TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);

                /* A local SB change revokes the audio route even when the audio
                 * peer has received no unsolicited update. */
                TEST_ASSERT(rig_set_func(rig, RIG_VFO_A, RIG_FUNC_DUAL_WATCH, 0) == RIG_OK);
                TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                           &got, 0, NULL) == -RIG_EIO && got == 0);
                TEST_ASSERT(rig_stream_close(rig, rx) == RIG_OK);
                TEST_ASSERT(rig_set_func(rig, RIG_VFO_A, RIG_FUNC_DUAL_WATCH, 1) == RIG_OK);
                TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
                int lost_udp = choice == 3;
                struct radio *lost = &peers[lost_udp];
                pthread_mutex_lock(&lost->lock);
                if (lost_udp)
                {
                    lost->stop = 1;
                    TEST_CHECK(SSL_shutdown(lost->tls_socket) >= 0);
                }
                else { TEST_CHECK(shutdown(lost->client, SHUT_RDWR) == 0); }
                pthread_mutex_unlock(&lost->lock);

                if (lost == audio_peer)
                {
                    TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                               &got, 2000, NULL) == -RIG_EIO);
                    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) == RIG_OK
                               && !strcmp(reply, cat_udp ? "FA00014074000" : "FA00014075000"));
                }
                else
                {
                    TEST_CHECK(k4_network_query_fresh(rig, "FA", reply, sizeof(reply)) < 0);
                    inject_audio(audio_peer, 1);
                    TEST_CHECK(rig_stream_read(rig, rx, samples, sizeof(samples),
                                               &got, 2000, NULL) == RIG_OK);
                    TEST_CHECK(got == sizeof(expected) && !memcmp(samples, expected, sizeof(expected)));
                }
            }
            TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
            TEST_CHECK(rig_close(rig) == RIG_OK);
            rig_cleanup(rig);
            stop(&peers[0]);
            stop(&peers[1]);
            TEST_CHECK(control->fa_queries > 0);
            TEST_CHECK(control->fa_sets == (mixed && !cat_udp));
            TEST_CHECK(peers[!cat_udp].fa_sets == 0);
            struct radio *route = mixed ? &peers[0] : audio_peer;
            TEST_CHECK(route->sub_queries > 0 && route->mix_queries > 0);
            if (mixed) { TEST_CHECK(!peers[1].sub_queries && !peers[1].mix_queries); }
            TEST_CHECK(control->authenticated && control->connections == 1);
            TEST_CHECK(peers[!cat_udp].authenticated == mixed);
            TEST_CHECK(peers[!cat_udp].connections == mixed);
            TEST_CHECK(peers[!cat_udp].keys == 0 && peers[!cat_udp].unkeys == 0);
            TEST_CHECK(control->keys == (mixed && !cat_udp));
        }
    }
}

static void test_split_setter_checks_cat_transport(void)
{
    for (int cat_udp = 0; cat_udp <= 1; ++cat_udp)
    {
        struct radio tcp, udp;
        TEST_ASSERT(start_pair(&tcp, &udp) == 0);
        tcp.tls = udp.tls = 1;
        struct radio *control = cat_udp ? &udp : &tcp;
        control->freq_b = 14074000;
        RIG *rig = configure(control, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_transport"),
                                 cat_udp ? "tcp" : "udp") == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        TEST_CHECK(rig_set_split_freq_mode(rig, RIG_VFO_B, 14074000, RIG_MODE_RTTY,
                                           600) == (cat_udp ? -RIG_ENAVAIL : RIG_OK));

        if (cat_udp)
        {
            TEST_CHECK(k4_network_transaction(rig, "AG015;FA00014074000;", NULL, 0) == -RIG_ENAVAIL);
            TEST_CHECK(k4_network_transaction(rig, "AG015;FB00014074000", NULL, 0) == -RIG_ENAVAIL);
            TEST_CHECK(k4_network_transaction(rig, "AG015;FT1;", NULL, 0) == -RIG_ENAVAIL);
            TEST_CHECK(k4_network_transaction(rig, "AG015;FR0;", NULL, 0) == -RIG_ENAVAIL);
            TEST_CHECK(k4_network_transaction(rig, "AG015;FT2;", NULL, 0) == -RIG_EINVAL);
            TEST_CHECK(k4_network_transaction(rig, "AG015;FA123;", NULL, 0) == -RIG_EINVAL);
            TEST_CHECK(rig_set_func(rig, RIG_VFO_A, RIG_FUNC_MUTE, 1) == -RIG_ENAVAIL);
        }

        char reply[32];
        TEST_CHECK(k4_network_transaction(rig, "FB;", reply, sizeof(reply)) == RIG_OK
                   && !strcmp(reply, "FB00014074000"));
        rig_close(rig);
        rig_cleanup(rig);
        stop(&tcp);
        stop(&udp);
        TEST_CHECK(control->fa_sets == 0 && control->fb_sets == 0 && control->fr_sets == 0);
        TEST_CHECK(control->mode_sets[0] == 0 && control->data_sets[0] == 0 && control->width_sets[0] == 0);
        TEST_CHECK(control->mode_sets[1] == !cat_udp && control->data_sets[1] == !cat_udp);
        TEST_CHECK(control->width_sets[1] == !cat_udp && control->ft_sets == !cat_udp);
        TEST_CHECK(control->split == !cat_udp && control->receiver_gain[0][0] == 0);
    }
}

static void test_audio_transport_auth_failure_allows_reopen(void)
{
    struct radio control, audio_peer;
    TEST_ASSERT(start_pair(&control, &audio_peer) == 0);
    control.tls = audio_peer.tls = 1;
    audio_peer.reject_auth = 1;
    RIG *rig = configure(&control, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_transport"),
                             "udp") == RIG_OK);
    TEST_CHECK(rig_open(rig) < 0);
    stop(&control);
    stop(&audio_peer);
    TEST_CHECK(control.authenticated && audio_peer.connections == 1 && !audio_peer.authenticated);

    TEST_ASSERT(start_pair(&control, &audio_peer) == 0);
    control.tls = audio_peer.tls = 1;
    char address[64];
    snprintf(address, sizeof(address), "127.0.0.1:%d", control.port);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), address) == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                             control.password_path) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    inject_audio(&audio_peer, 1);
    int16_t pcm[4];
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 2000, NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(pcm) && pcm[0] == INT16_MIN && pcm[2] == 1234);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
    stop(&control);
    stop(&audio_peer);
    TEST_CHECK(control.authenticated && audio_peer.authenticated);
}

static void test_mixed_transport_requires_matching_serials(void)
{
    struct radio control, audio_peer;
    TEST_ASSERT(start_pair(&audio_peer, &control) == 0);
    control.tls = audio_peer.tls = 1;
    audio_peer.serial = 54321;
    RIG *rig = configure(&control, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_transport"),
                             "tcp") == RIG_OK);
    TEST_CHECK(rig_open(rig) == -RIG_ECONF);
    rig_cleanup(rig);
    stop(&control);
    stop(&audio_peer);
    TEST_CHECK(control.authenticated && audio_peer.authenticated);
}

static void test_dtls_udp_cat_after_lost_reports(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 1000) == RIG_OK);
    char reply[32];
    TEST_ASSERT(k4_network_transaction(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(strcmp(reply, "FA00010136000") == 0);

    pthread_mutex_lock(&m.lock);
    m.freq_a = 14074000;  /* Its unsolicited change report was lost. */
    m.hold_pong = 1;
    pthread_mutex_unlock(&m.lock);
    int held = 0;
    int64_t deadline = test_now_ms() + 5000;

    while (!held && test_now_ms() < deadline)
    {
        usleep(10000);
        pthread_mutex_lock(&m.lock);
        held = m.held_pongs;
        pthread_mutex_unlock(&m.lock);
    }

    TEST_ASSERT(held > 0);
    TEST_CHECK(k4_network_transaction(rig, "FA", reply, sizeof(reply)) == RIG_OK);
    TEST_CHECK(strcmp(reply, "FA00014074000") == 0);
    value_t power = {.f = 0.5f};
    TEST_CHECK(rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER, power) == RIG_OK);
    ptt_t ptt;
    TEST_CHECK(rig_get_ptt(rig, RIG_VFO_CURR, &ptt) == RIG_OK && ptt == RIG_PTT_OFF);
    split_t split;
    vfo_t tx_vfo;
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx_vfo) == RIG_OK
               && split == RIG_SPLIT_OFF);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_A, 14100000) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_B, 14200000) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B) == -RIG_ENAVAIL);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.fa_sets == 0 && m.fb_sets == 0 && m.ft_sets == 0);
    TEST_CHECK(strcmp(m.power_set, "PC055H") == 0);
}

static void test_udp_open_skips_advisory_cat_and_allows_reopen(void)
{
    for (int mixed = 0; mixed <= 1; ++mixed)
    {
        struct radio tcp, udp;
        TEST_ASSERT(start_pair(&tcp, &udp) == 0);
        tcp.tls = udp.tls = 1;
        udp.drop_identity = 1;
        RIG *rig = configure(&udp, "Main");
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_transport"),
                                 mixed ? "tcp" : "same") == RIG_OK);
        TEST_CHECK(rig_open(rig) == -RIG_ETIMEOUT);
        TEST_CHECK(STATE(rig)->comm_state == 0);
        stop(&tcp);
        stop(&udp);
        TEST_CHECK(udp.authenticated && udp.identity_queries == 1 && udp.settings == 0);
        TEST_CHECK(tcp.connections == 0);

        TEST_ASSERT(start_pair(&tcp, &udp) == 0);
        tcp.tls = udp.tls = 1;
        udp.drop_power_query = 1;
        char address[64];
        snprintf(address, sizeof(address), "127.0.0.1:%d", udp.port);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), address) == RIG_OK);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "k4_password_file"),
                                 udp.password_path) == RIG_OK);
        TEST_ASSERT(rig_open(rig) == RIG_OK);
        pthread_mutex_lock(&udp.lock);
        TEST_CHECK(udp.identity_queries == 1 && udp.power_queries == 0 && udp.fr_queries == 0);
        TEST_CHECK(udp.fa_queries == 0 && udp.fb_queries == 0 && udp.ft_queries == 0);
        udp.freq_a = 14081230;
        pthread_mutex_unlock(&udp.lock);
        freq_t freq = 0;
        TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK && freq == 14081230);
        rig_close(rig);
        rig_cleanup(rig);
        stop(&tcp);
        stop(&udp);
        TEST_CHECK(udp.fa_queries == 1 && udp.power_queries == 0);
        TEST_CHECK(udp.em_queries == (mixed ? 0 : 2));
        TEST_CHECK(tcp.authenticated == mixed && tcp.em_queries == mixed);
    }
}

static void test_dtls_udp_drops_duplicate_and_late_audio(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);

    pthread_mutex_lock(&m.lock);
    const int32_t old_pcm[4] = {123, 456, 789, 0};
    m.rx_sequence = 120;
    TEST_CHECK(send_em0_samples(&m, 1, old_pcm, old_pcm, 4) == 0);
    TEST_CHECK(audio_samples(&m, 254, 4, 1010) == 0);
    TEST_CHECK(audio_samples(&m, 255, 4, 1011) == 0);
    TEST_CHECK(audio_samples(&m, 255, 4, 2222) == 0); /* duplicate */
    m.rx_sequence = 253;
    TEST_CHECK(send_em0_samples(&m, 1, old_pcm, old_pcm, 4) == 0);
    TEST_CHECK(audio_samples(&m, 0, 4, 1012) == 0);
    pthread_mutex_unlock(&m.lock);

    int16_t rx_pcm[12] = {0};
    size_t total = 0;

    while (total < sizeof(rx_pcm))
    {
        size_t got = 0;
        TEST_ASSERT(rig_stream_read(rig, rx, (unsigned char *)rx_pcm + total,
                                    sizeof(rx_pcm) - total, &got, 1000, NULL) == RIG_OK);
        total += got;
    }

    for (int i = 0; i < 4; ++i)
    {
        TEST_CHECK(rx_pcm[i] == 1010);
        TEST_CHECK(rx_pcm[4 + i] == 1011);
        TEST_CHECK(rx_pcm[8 + i] == 1012);
    }

    TEST_CHECK(rx->dropped_samples_gap == 0 && rx->gaps_unknown == 0);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_dtls_udp_initial_encoding_deadline(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);

    const int32_t old_pcm[4] = {123, 456, 789, 0};
    const int64_t watchdog = test_now_ms() + 4500;
    int rc;
    do
    {
        pthread_mutex_lock(&m.lock);
        send_em0_samples(&m, 1, old_pcm, old_pcm, 4);
        pthread_mutex_unlock(&m.lock);
        int16_t pcm[4];
        size_t got = 0;
        rc = rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 25, NULL);
        TEST_CHECK(got == 0);
    }
    while (rc == -RIG_ETIMEOUT && test_now_ms() < watchdog);

    TEST_CHECK(rc == -RIG_EIO && rig_stream_get_samples_written(rx) == 0);
    char reply[16];
    TEST_CHECK(k4_network_transaction(rig, "FA", reply, sizeof(reply)) == -RIG_EPROTO);
    rig_stream_close(rig, rx);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

static void test_dtls_udp_em0_rx(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em0") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                0, &rx) == RIG_OK);
    int32_t left[4] = {1000 * 256, -2000 * 256, 4000 * 256, -8000 * 256};
    int32_t right[4] = {0};
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(send_em0_samples(&m, 1, left, right, 4) == 0);
    pthread_mutex_unlock(&m.lock);
    float rx_pcm[4] = {0};
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, rx_pcm, sizeof(rx_pcm), &got, 1000,
                               NULL) == RIG_OK);
    TEST_CHECK(got == sizeof(rx_pcm));
    TEST_CHECK(fabsf(rx_pcm[0] - 1000.0f / 32768.0f) < 1e-7f);
    rig_stream_close(rig, rx);

    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}

#ifdef HAVE_K4_OPUS
static void test_dtls_udp_opus_em3_rx(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_set_conf(rig, rig_token_lookup(rig, "k4_audio_format"),
                            "em3") == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream_fmt(rig, 0, RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                0, &rx) == RIG_OK);
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(12000, 2, OPUS_APPLICATION_VOIP, &err);
    TEST_ASSERT(enc != NULL && err == OPUS_OK);

    for (int f = 0; f < 6; ++f)
    {
        float stereo[240 * 2];

        for (int i = 0; i < 240; ++i)
        {
            double t = (double)(f * 240 + i) / 12000.0;
            stereo[i * 2] = (float)(0.5 * sin(2 * 3.141592653589793 * 1000.0 * t));
            stereo[i * 2 + 1] = 0.0f;
        }

        unsigned char pkt[512];
        int plen = opus_encode_float(enc, stereo, 240, pkt, sizeof(pkt));
        TEST_ASSERT(plen > 0);
        pthread_mutex_lock(&m.lock);
        TEST_CHECK(send_em_opus_packet(&m, 3, pkt, (size_t)plen, 240) == 0);
        pthread_mutex_unlock(&m.lock);
    }

    opus_encoder_destroy(enc);

    float rx_buf[240 * 6];
    size_t rx_total = 0;

    while (rx_total < sizeof(rx_buf))
    {
        size_t got = 0;
        TEST_ASSERT(rig_stream_read(rig, rx, (unsigned char *)rx_buf + rx_total,
                                    sizeof(rx_buf) - rx_total, &got, 1000, NULL) == RIG_OK);
        rx_total += got;
    }

    double energy = 0.0;

    for (int i = 240 * 2; i < 240 * 6; ++i) { energy += (double)rx_buf[i] * rx_buf[i]; }

    TEST_CHECK(sqrt(energy / (240.0 * 4.0)) > 0.25);
    rig_stream_close(rig, rx);

    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
}
#endif

static void test_dtls_udp_close_with_default_sigpipe(void)
{
    struct radio m;
    TEST_ASSERT(start_udp(&m) == 0);
    m.tls = 1;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    freq_t f = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &f) == RIG_OK);
#ifdef SIGPIPE
    void (*previous)(int) = signal(SIGPIPE, SIG_DFL);
    TEST_ASSERT(previous != SIG_ERR);
#endif
    TEST_CHECK(rig_close(rig) == RIG_OK);
#ifdef SIGPIPE
    signal(SIGPIPE, previous);
#endif
    rig_cleanup(rig);
    stop(&m);
}

static void test_oversized_cat_and_dv1_rx_invalidation(void)
{
    struct radio m;
    TEST_ASSERT(start(&m) == 0);
    m.sub = 0;
    RIG *rig = configure(&m, "Main");
    TEST_ASSERT(rig != NULL && rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);

    char long_token[420];
    memcpy(long_token, "MN", 2);
    memset(long_token + 2, 'A', 400);
    strcpy(long_token + 402, ";FA00014074000;");
    pthread_mutex_lock(&m.lock);
    m.freq_a = 14074000;
    TEST_CHECK(cat(&m, long_token) == 0);
    pthread_mutex_unlock(&m.lock);

    freq_t freq = 0;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) == RIG_OK && freq == 14074000);

    rig_stream_t *rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_DIVERSITY, 1) == RIG_OK);
    int16_t pcm[4];
    size_t got = 0;
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 500, NULL) != RIG_OK);
    rig_stream_close(rig, rx);

    /* Unsolicited DV1; while sub RX was disabled also invalidates Main RX. */
    pthread_mutex_lock(&m.lock);
    m.sub = 0;
    pthread_mutex_unlock(&m.lock);
    rx = NULL;
    TEST_ASSERT(open_stream(rig, 0, 12000, 1, 0, &rx) == RIG_OK);
    pthread_mutex_lock(&m.lock);
    TEST_CHECK(cat(&m, "DV1;") == 0);
    pthread_mutex_unlock(&m.lock);
    TEST_CHECK(rig_stream_read(rig, rx, pcm, sizeof(pcm), &got, 500, NULL) != RIG_OK);
    rig_stream_close(rig, rx);

    /* Fire-and-forget setter right before close with unread RX audio must survive graceful TCP shutdown. */
    inject_audio(&m, 1);
    TEST_CHECK(rig_set_func(rig, RIG_VFO_A, RIG_FUNC_NB, 1) == RIG_OK);
    rig_close(rig);
    rig_cleanup(rig);
    stop(&m);
    TEST_CHECK(m.noise_blanker[0] == 1);
    TEST_CHECK(m.bad == 0 && m.keys == 0);
}

TEST_LIST =
{
    {"tx_lead_send_deadline_matches_admission", test_tx_lead_send_deadline_matches_admission},
    {"clocked_tx_lead_delivers_full_waveform", test_clocked_tx_lead_delivers_full_waveform},
    {"raw_short_tx_tail", test_raw_short_tx_tail},
    {"drained_tx_restarts_after_idle", test_drained_tx_restarts_after_idle},
    {"tx_lead_exhaustion_fails_drain", test_tx_lead_exhaustion_fails_drain},
    {"open_prerequisite_diagnostics", test_open_prerequisite_diagnostics},
    {"authentication_failure", test_authentication_failure},
    {"tls_psk_session", test_tls_psk_session},
    {"cat_capabilities_and_power_states", test_cat_capabilities_and_power_states},
    {"native_gain_controls", test_native_gain_controls},
    {"receiver_gains_and_mute", test_receiver_gains_and_mute},
    {"netrigctl_cat_and_audio", test_netrigctl_cat_and_audio},
    {"stream_configuration_bounds_and_opt_in", test_stream_configuration_bounds_and_opt_in},
    {"receiver_selection_fragmented_cat", test_receiver_selection_and_fragmented_cat},
    {"rx_sequence_gaps", test_rx_sequence_gaps},
    {"rx_burst_after_stall", test_rx_burst_after_stall},
    {"rx_routing_does_not_gate_tx", test_rx_routing_does_not_gate_tx},
    {"serial_mismatch_precedes_setup", test_serial_mismatch_precedes_setup},
    {"unsolicited_route_invalidates_rx", test_unsolicited_routing_change_invalidates_rx},
    {"fresh_query_fences_older_response", test_fresh_query_fences_older_response},
    {"retained_query_observes_rollback", test_retained_query_observes_rollback},
    {"network_setters_verify_retained_state", test_network_setters_verify_retained_state},
    {"tcp_first_send_position", test_tcp_first_send_position},
    {"network_confirmation_window", test_network_confirmation_window},
    {"cat_rejection_correlation", test_cat_rejection_correlation},
    {"cat_timeouts_preserve_reply_correlation", test_cat_timeouts_preserve_reply_correlation},
    {"missing_pong_with_live_rx", test_missing_pong_with_live_rx},
    {"public_getters_bypass_network_cache", test_public_getters_bypass_network_cache},
    {"k4_if_cache_and_split_verification", test_k4_if_cache_and_split_verification},
    {"k4_split_preserves_other_vfo", test_k4_split_preserves_other_vfo},
    {"k4_split_current_after_ptt", test_k4_split_current_after_ptt},
    {"k4_split_current_aliases", test_k4_split_current_aliases},
    {"split_mode_and_data_vfo_isolation", test_split_mode_and_data_vfo_isolation},
    {"network_vox_report_group", test_network_vox_report_group},
    {"native_power_units", test_native_power_units},
    {"meter_carrier_and_vfo_operations", test_meter_carrier_and_vfo_operations},
    {"oversized_cat_and_dv1_rx_invalidation", test_oversized_cat_and_dv1_rx_invalidation},
    {"large_state_dump_preserves_routing", test_large_state_dump_preserves_routing},
    {"explicit_route_query_supersedes_startup_report", test_explicit_route_query_supersedes_startup_report},
    {"tls_reader_hold_preserves_rx", test_tls_reader_hold_preserves_rx},
    {"tls_reader_stalls", test_tls_reader_stalls},
    {"tls_reader_stall_with_tx_lead", test_tls_reader_stall_with_tx_lead},
    {"tx_partial_drain_abort_preserves_rx", test_tx_partial_drain_abort_preserves_rx},
    {"tx_requires_cat_ptt_configuration", test_tx_requires_cat_ptt_configuration},
    {"first_write_ptt_wait_is_bounded", test_first_write_ptt_wait_is_bounded},
    {"first_write_waits_for_ptt_confirmation", test_first_write_waits_for_ptt_confirmation},
    {"close_fences_inflight_ptt_ack", test_close_fences_inflight_ptt_ack},
    {"delayed_ptt_transition", test_delayed_ptt_transition},
    {"external_rx_revokes_audio_authority", test_external_rx_revokes_audio_authority},
    {"external_rx_before_tx_stream_open", test_external_rx_before_tx_stream_open},
    {"late_ptt_confirmation", test_late_ptt_confirmation},
    {"ptt_refusal_preserves_cat_rx", test_ptt_refusal_preserves_cat_and_rx},
    {"band_change_requires_confirmed_rx", test_band_change_requires_confirmed_rx},
    {"invalid_ptt_readback", test_invalid_ptt_readback},
    {"tx_pacing_recovery", test_tx_pacing_recovery},
    {"clocked_tx_preserves_sample_timeline", test_clocked_tx_preserves_sample_timeline},
    {"clocked_halt_restart_discards_old_audio", test_clocked_halt_restart_discards_old_audio},
    {"tls_disconnect_with_default_sigpipe", test_tls_disconnect_with_default_sigpipe},
    {"malformed_frame_revokes_active_tx", test_malformed_frame_revokes_active_tx},
    {"malformed_frames_fail_stream", test_malformed_frames_fail_stream},
    {"coalesced_disconnect_reopen", test_coalesced_frames_disconnect_and_reopen},
    {"net_password_auth_and_conflict", test_net_password_auth_and_conflict},
    {"em0_rx_decodes_24bit_s32le", test_em0_rx_decodes_24bit_s32le},
    {"em0_tx_encodes_24bit_s32le_clamped", test_em0_tx_encodes_24bit_s32le_clamped},
    {"em0_and_em1_mismatch_rejected", test_em0_and_em1_mismatch_rejected},
    {"startup_em_readback", test_startup_em_readback},
#ifdef HAVE_K4_OPUS
    {"opus_tx_burst_boundaries", test_opus_tx_burst_boundaries},
    {"opus_tx_continuous_burst", test_opus_tx_continuous_burst},
    {"netrigctl_opus_partial_final_burst", test_netrigctl_opus_partial_final_burst},
    {"opus_em2_rx_tx_roundtrip", test_opus_em2_rx_tx_roundtrip},
    {"opus_em3_float_rx_tx_roundtrip", test_opus_em3_float_rx_tx_roundtrip},
    {"opus_tx_mono_and_bitrate_config", test_opus_tx_mono_and_bitrate_config},
    {"opus_tcp_backlog", test_opus_tcp_backlog},
#else
    {"opus_rejected_when_unbuilt", test_opus_rejected_when_unbuilt},
#endif
    {"dtls_udp_session_cat_and_em1_rx", test_dtls_udp_session_cat_and_em1_rx},
    {"dtls_udp_rejects_plaintext", test_dtls_udp_rejects_plaintext},
    {"cat_and_audio_transport_selection", test_cat_and_audio_transport_selection},
    {"split_setter_checks_cat_transport", test_split_setter_checks_cat_transport},
    {"audio_transport_auth_failure_allows_reopen", test_audio_transport_auth_failure_allows_reopen},
    {"mixed_transport_requires_matching_serials", test_mixed_transport_requires_matching_serials},
    {"dtls_udp_cat_after_lost_reports", test_dtls_udp_cat_after_lost_reports},
    {"udp_open_skips_advisory_cat_and_allows_reopen", test_udp_open_skips_advisory_cat_and_allows_reopen},
    {"dtls_udp_drops_duplicate_and_late_audio", test_dtls_udp_drops_duplicate_and_late_audio},
    {"dtls_udp_initial_encoding_deadline", test_dtls_udp_initial_encoding_deadline},
    {"dtls_udp_em0_rx", test_dtls_udp_em0_rx},
    {"dtls_udp_close_with_default_sigpipe", test_dtls_udp_close_with_default_sigpipe},
#ifdef HAVE_K4_OPUS
    {"dtls_udp_opus_em3_rx", test_dtls_udp_opus_em3_rx},
#endif
#ifdef HAVE_SAMPLERATE
    {"converted_abort_discards_pending", test_converted_abort_discards_pending_audio},
    {"finite_converted_tx", test_finite_converted_tx},
    {"converted_tx_eob_flushes_resampler_tail", test_converted_tx_eob_flushes_resampler_tail},
#endif
    {NULL, NULL}
};
#endif
