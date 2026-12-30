/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Elecraft Remote Protocol A1: one authenticated CAT/PCM session. */
#include "hamlib/config.h"
#if defined(_WIN32) && defined(HAVE_K4_OPENSSL)
/* SIO_TCP_INFO is probed on the connected socket at runtime. */
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0a00
#undef NTDDI_VERSION
#define NTDDI_VERSION 0x0a000003
#endif
#include "k4_network.h"

#if defined(HAVE_K4_OPENSSL)

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/tcp.h>
#ifdef __linux__
#include <linux/sockios.h>
#endif
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#endif
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#ifdef HAVE_K4_OPUS
#include <opus.h>
#endif

#include "hamlib/port.h"
#include "cache.h"
#include "elecraft.h"
#include "kenwood.h"
#include "misc.h"
#include "rig_internal.h"
#include "stream.h"
#include "stream_time.h"
#include "stream_tx_lead.h"

#define K4_FRAME_MAX 262144
#define K4_CAT_MAX 256
#define K4_TX_SAMPLES (12 * K4_TX_FRAME_MS)
#define K4_TLS_RECORD_OVERHEAD 128
#define K4_TIMEOUT_MS 2000
#define K4_LIVENESS_MS 5000
#define K4_PASSWORD TOKEN_BACKEND(901)
#define K4_TLS TOKEN_BACKEND(902)
#define K4_RECEIVER TOKEN_BACKEND(904)
#define K4_SERIAL TOKEN_BACKEND(905)
#define K4_TX_BACKLOG TOKEN_BACKEND(906)
#define K4_TX_STALL TOKEN_BACKEND(907)
#define K4_RX_BUFFER TOKEN_BACKEND(908)
#define K4_PTT_WAIT TOKEN_BACKEND(909)
#define K4_LATENCY TOKEN_BACKEND(910)
#define K4_NODELAY TOKEN_BACKEND(911)
#define K4_RECORD TOKEN_BACKEND(912)
#define K4_TX_LEAD TOKEN_BACKEND(913)
#define K4_NET_PASSWORD TOKEN_BACKEND(914)
#define K4_AUDIO_FORMAT TOKEN_BACKEND(915)
#define K4_OPUS_BITRATE TOKEN_BACKEND(916)
#define K4_OPUS_TX_CHANNELS TOKEN_BACKEND(917)
#define K4_TRANSPORT TOKEN_BACKEND(918)
#define K4_AUDIO_TRANSPORT TOKEN_BACKEND(919)

#define K4_PSK_CIPHERS \
    "ECDHE-PSK-AES256-CBC-SHA384:ECDHE-PSK-CHACHA20-POLY1305:" \
    "DHE-PSK-AES256-GCM-SHA384:DHE-PSK-CHACHA20-POLY1305:" \
    "RSA-PSK-AES256-GCM-SHA384:RSA-PSK-CHACHA20-POLY1305:" \
    "PSK-AES256-CBC-SHA384:PSK-AES256-CBC-SHA"

#ifdef _WIN32
typedef SOCKET k4_socket_t;
typedef WSAPOLLFD k4_pollfd_t;
#define K4_INVALID_SOCKET INVALID_SOCKET
static int k4_poll(k4_pollfd_t *fds, unsigned long nfds, int timeout_ms)
{
    return WSAPoll(fds, nfds, timeout_ms);
}
static void k4_close_socket(k4_socket_t fd)
{
    closesocket(fd);
}
static void k4_shutdown_socket(k4_socket_t fd)
{
    shutdown(fd, SD_BOTH);
}
static void k4_shutdown_write(k4_socket_t fd)
{
    shutdown(fd, SD_SEND);
}
static int k4_set_nonblock(k4_socket_t fd)
{
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode);
}
static int k4_sock_errno(void)
{
    return WSAGetLastError();
}
static int k4_sock_wouldblock(int err)
{
    return err == WSAEWOULDBLOCK || err == WSAEINTR;
}
static int k4_sock_inprogress(int err)
{
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}
static void k4_sleep_ms(int ms)
{
    Sleep((DWORD)(ms > 0 ? ms : 1));
}
static int k4_send(k4_socket_t fd, const void *buf, size_t len)
{
    return (int)send(fd, (const char *)buf, (int)len, 0);
}
static int k4_recv(k4_socket_t fd, void *buf, size_t len)
{
    return (int)recv(fd, (char *)buf, (int)len, 0);
}
#else
typedef int k4_socket_t;
typedef struct pollfd k4_pollfd_t;
#define K4_INVALID_SOCKET (-1)
static int k4_poll(k4_pollfd_t *fds, unsigned long nfds, int timeout_ms)
{
    return poll(fds, (nfds_t)nfds, timeout_ms);
}
static void k4_close_socket(k4_socket_t fd)
{
    close(fd);
}
static void k4_shutdown_socket(k4_socket_t fd)
{
    shutdown(fd, SHUT_RDWR);
}
static void k4_shutdown_write(k4_socket_t fd)
{
    shutdown(fd, SHUT_WR);
}
static int k4_set_nonblock(k4_socket_t fd)
{
    return fcntl(fd, F_SETFL, O_NONBLOCK);
}
static int k4_sock_errno(void)
{
    return errno;
}
static int k4_sock_wouldblock(int err)
{
    return err == EAGAIN || err == EWOULDBLOCK || err == EINTR;
}
static int k4_sock_inprogress(int err)
{
    return err == EINPROGRESS;
}
static void k4_sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static int k4_send(k4_socket_t fd, const void *buf, size_t len)
{
#ifdef MSG_NOSIGNAL
    return (int)send(fd, buf, len, MSG_NOSIGNAL);
#else
    return (int)send(fd, buf, len, 0);
#endif
}
static int k4_recv(k4_socket_t fd, void *buf, size_t len)
{
    return (int)recv(fd, buf, len, 0);
}
#endif

struct k4_cache
{
    char key[4];
    char value[K4_CAT_MAX];
};

enum k4_tx_recovery { K4_RECOVERY_NONE, K4_RECOVERY_RX, K4_RECOVERY_QUIET,
                      K4_RECOVERY_PONG, K4_RECOVERY_TQ, K4_RECOVERY_BLOCKED
                    };

enum k4_tx_confirmation { K4_TX_UNCONFIRMED, K4_TX_CONFIRMING, K4_TX_OBSERVED };

enum k4_audio_transport { K4_AUDIO_SAME, K4_AUDIO_TCP, K4_AUDIO_UDP };
enum k4_readback { K4_FIRST_REPLY, K4_RETAINED_REPLY, K4_UDP_STARTUP_EM };

struct k4_settings
{
    char password_file[1024];
    char net_password[256];
    char serial[16];
    int tls, receiver, encode_mode, opus_bitrate, opus_tx_channels;
    int tx_backlog_ms, tx_stall_ms, rx_buffer_ms, ptt_wait_ms, latency, record_ms;
    enum k4_audio_transport audio_transport;
};

struct k4_session
{
    RIG *rig;
    struct k4_settings *config;
    struct k4_session *separate_audio;
    pthread_mutex_t lock;
    pthread_mutex_t transaction;
    pthread_mutex_t ptt_lock;
    pthread_cond_t changed;
    int changed_monotonic;
    pthread_t thread;
    int started, stop, error;
    int tx_queue_available;
#ifdef _WIN32
    uint64_t tcp_retransmitted;
#endif
    k4_socket_t fd;
    int udp, authority, need_rx;
    int tx_new_burst;
#ifdef HAVE_K4_OPUS
    OpusDecoder *rx_opus;
    OpusEncoder *tx_opus;
    int16_t rx_opus_s16[2880 * 2];
    float rx_opus_f32[2880 * 2];
#endif
    unsigned generation;
    unsigned tx_generation;
    enum k4_tx_confirmation tx_confirmation;
    enum k4_tx_recovery tx_recovery;
    int64_t recovery_deadline, recovery_next_query;
    unsigned char password[256];
    size_t password_len;
    SSL_CTX *ssl_ctx;
    SSL *ssl;
    struct rig_stream *rx, *tx;
    int rx_route_valid, rx_sub_enabled;
    uint64_t last_drain_target, audio_start_index;
    int64_t next_audio, last_receive, last_ping, pong_deadline;
    int tx_lead_ms;
    struct stream_tx_lead tx_lead;
    int64_t audio_lead_deadline_ms, audio_attempt_ms;
    int audio_write_attempted;
    int64_t command_deadline, opening_started;
    unsigned char sequence;
    int64_t tx_stalled_since, audio_write_started, rx_last_packet, rx_last_anchor,
            tx_started_ms;
    uint64_t rx_position, tx_sent_samples, tx_dropped_samples, tx_retired_samples;
    unsigned rx_count;
    unsigned char rx_sequence;
    int rx_sequence_valid;
    int64_t rx_encoding_deadline;
    unsigned char audio_wire[16384];
    size_t audio_wire_size, audio_wire_offset, audio_pcm_samples;
    uint64_t plain_bytes_sent;
    struct k4_opus_backlog opus_backlog;
    int16_t rx_pcm_s16[12000];
    float rx_pcm_f32[12000];
    unsigned char input[K4_FRAME_MAX + 12];
    size_t input_len;
    char cat[K4_CAT_MAX];
    size_t cat_len;
    int cat_overflow;
    struct k4_cache cache[128];
    size_t cache_count;
    char command[K4_CAT_MAX];
    char expected[4];
    char response[K4_CAT_MAX];
    int pending, sent, result, retained, retained_error;
    int awaiting_udp_em;
    int observing_setter, setter_error;
    char setter_expected[4];
    int barrier;
};

struct k4_backend
{
    struct k4_session control;
    struct k4_settings config;
};

static struct rig_caps k4net_caps;
static int k4_resolve_current(RIG *rig, vfo_t *vfo);

static const struct confparams k4_net_ext_levels[] =
{
    {TOK_TX_STAT, "txst", "TX status", "TX status", NULL, RIG_CONF_CHECKBUTTON, {}},
    {TOK_RIT_CLR, "ritclr", "RIT clear", "RIT clear", NULL, RIG_CONF_BUTTON, {}},
    {TOK_LINK_VFOS, "link_vfos", "Link VFOs", "Link VFOs", NULL, RIG_CONF_CHECKBUTTON, {}},
    {0}
};

static const struct confparams k4_net_ext_parms[] =
{
    {TOK_RIT, "rit", "RIT", "RIT", NULL, RIG_CONF_CHECKBUTTON, {}},
    {TOK_XIT, "xit", "XIT", "XIT", NULL, RIG_CONF_CHECKBUTTON, {}},
    {0}
};

static const struct rig_stream_caps k4_stream_caps[] =
{
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_S16 | RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = {12000}, .channels = {1}, .max_streams = 1
    },
    {
        .type = RIG_STREAM_TYPE_AUDIO_TX,
        .formats = RIG_STREAM_FORMAT_PCM_S16 | RIG_STREAM_FORMAT_PCM_F32,
        .sample_rates = {12000}, .channels = {1, 2}, .max_streams = 1
    },
    { 0 }
};

static rig_stream_format_t session_pcm_format(const struct k4_session *s)
{
    return (s->config->encode_mode == 0 || s->config->encode_mode == 3)
           ? RIG_STREAM_FORMAT_PCM_F32
           : RIG_STREAM_FORMAT_PCM_S16;
}

static int session_tx_channels(const struct k4_session *s)
{
    return s->config->encode_mode >= 2 ? s->config->opus_tx_channels : 2;
}

static size_t tx_bytes_per_ms(const struct k4_session *s)
{
    return s->config->encode_mode == 0 ? 96 : 48;
}

static const struct confparams k4_config[] =
{
    {
        K4_PASSWORD, "k4_password_file", "K4 password file",
        "Owner-only regular file containing one UTF-8 password line", "",
        RIG_CONF_STRING, {}
    },
    {
        K4_NET_PASSWORD, "net_password", "Network password",
        "Write-only K4 authentication password (alternative to k4_password_file)", "",
        RIG_CONF_STRING, {}
    },
    {
        K4_TLS, "k4_tls", "K4 TLS", "TLS-PSK (0 explicitly selects plaintext SHA384 authentication)",
        "1", RIG_CONF_CHECKBUTTON, {}
    },
    {
        K4_SERIAL, "k4_serial", "Expected K4 serial", "Refuse a different radio before session setup", "",
        RIG_CONF_STRING, {}
    },
    {
        K4_RECEIVER, "net_audio_receiver", "Network receiver",
        "Select Main (left) or Sub (right); requires verified unmixed routing",
        "0", RIG_CONF_COMBO, { .c = { .combostr = { "Main", "Sub", NULL } } }
    },
    {
        K4_TX_LEAD, "net_tx_lead_ms", "Experimental TX sender lead (ms)",
        "0 keeps legacy pacing; 100 or 200 enables bounded burst and replenishment. "
        "Latched at TX stream open; does not measure radio FIFO occupancy", "0",
        RIG_CONF_NUMERIC, { .n = {0, 200, 100} }
    },
    {
        K4_TX_BACKLOG, "k4_tx_backlog_ms", "TX host backlog (ms)",
        "Maximum host TCP audio backlog; already delivered bytes cannot be recalled", "200",
        RIG_CONF_NUMERIC, { .n = {50, K4_MAX_TX_BACKLOG_MS, 1} }
    },
    {
        K4_TX_STALL, "k4_tx_stall_ms", "TX stall budget (ms)",
        "End only TX after sustained host congestion", "1500",
        RIG_CONF_NUMERIC, { .n = {500, 5000, 1} }
    },
    {
        K4_RX_BUFFER, "k4_rx_buffer_ms", "RX burst capacity (ms)",
        "Minimum RX ring capacity for TCP bursts", "3000",
        RIG_CONF_NUMERIC, { .n = {1000, 10000, 1} }
    },
    {
        K4_PTT_WAIT, "k4_ptt_wait_ms", "PTT confirmation wait (ms)",
        "Confirmation budget for CAT PTT transitions and first writes", "2000",
        RIG_CONF_NUMERIC, { .n = {500, 5000, 1} }
    },
    {
        K4_LATENCY, "k4_stream_latency", "Opt-in radio streaming latency",
        "-1 leaves the shared radio setting unchanged; 0..7 sends SL explicitly", "-1",
        RIG_CONF_NUMERIC, { .n = {-1, 7, 1} }
    },
    {
        K4_RECORD, "k4_tx_record_ms", "Incomplete TX record deadline (ms)",
        "Session failure deadline for an immutable record already started in TLS or TCP", "5000",
        RIG_CONF_NUMERIC, { .n = {2000, 10000, 1} }
    },
    {
        K4_NODELAY, "k4_tcp_nodelay", "TCP_NODELAY status",
        "Read-only socket diagnostic", "0", RIG_CONF_STRING, {}
    },
    {
        K4_AUDIO_FORMAT, "k4_audio_format", "K4 audio format",
        "Wire audio encoding (em0=24-bit raw S32LE as PCM_F32, em1=16-bit raw PCM_S16, em2=Opus as PCM_S16, em3=Opus as PCM_F32)",
        "em1", RIG_CONF_COMBO, { .c = { .combostr = { "em0", "em1", "em2", "em3", NULL } } }
    },
    {
        K4_OPUS_BITRATE, "k4_opus_bitrate", "Opus TX bitrate",
        "Target bitrate in bps for EM2/EM3 TX Opus encoding (6000..128000)",
        "24000", RIG_CONF_NUMERIC, { .n = {6000, 128000, 1000} }
    },
    {
        K4_OPUS_TX_CHANNELS, "k4_opus_tx_channels", "Opus TX channels",
        "TX channel count for EM2/EM3 Opus encoding (1=mono, 2=stereo)",
        "2", RIG_CONF_NUMERIC, { .n = {1, 2, 1} }
    },
    {
        K4_TRANSPORT, "k4_transport", "K4 control transport",
        "TCP or DTLS 1.2 PSK over UDP. Keying, audio TX, and verified changes "
        "to VFO frequency and split require TCP",
        "tcp", RIG_CONF_COMBO, { .c = { .combostr = { "tcp", "udp", NULL } } }
    },
    {
        K4_AUDIO_TRANSPORT, "k4_audio_transport", "K4 audio transport",
        "Use the control session (same) or select TCP or UDP for audio. "
        "Different transports use two authenticated sessions; audio TX requires shared TCP",
        "same", RIG_CONF_COMBO, { .c = { .combostr = { "same", "tcp", "udp", NULL } } }
    },
    { .token = RIG_CONF_END }
};

static struct k4_session *session(RIG *rig)
{
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    struct k4_backend *backend = priv ? priv->data : NULL;
    return backend ? &backend->control : NULL;
}

static struct k4_session *audio_session(struct k4_session *control)
{
    return control->separate_audio ? control->separate_audio : control;
}

static int64_t now_ms(void)
{
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static int wait_changed_until(struct k4_session *s, int64_t deadline)
{
    int64_t remaining = deadline - now_ms();

    if (remaining <= 0) { return ETIMEDOUT; }

    if (s->changed_monotonic)
    {
        struct timespec until = {deadline / 1000, (deadline % 1000) * 1000000};
        return pthread_cond_timedwait(&s->changed, &s->lock, &until);
    }

#ifdef __APPLE__
    struct timespec relative = {remaining / 1000, (remaining % 1000) * 1000000};
    return pthread_cond_timedwait_relative_np(&s->changed, &s->lock, &relative);
#else

    /* A relative sleep bounds fallback waits without depending on wall-clock adjustments. */
    if (remaining > 10) { remaining = 10; }

    pthread_mutex_unlock(&s->lock);

    k4_sleep_ms((int)remaining);

    pthread_mutex_lock(&s->lock);

    return now_ms() >= deadline ? ETIMEDOUT : 0;

#endif
}

static void key_of(const char *command, char key[4])
{
    key[0] = command[0];
    key[1] = command[1];
    key[2] = command[2] == '$' ? '$' : 0;
    key[3] = 0;
}

static int traceable_cat(const char *text)
{
    static const char *numeric[] = {"PC", "FT", "FA", "FB", "TQ", "K4",
                                    "SN", "MD", "DT", "AN", "PP", "SB", "FX", "FR", "DV", "ER", NULL
                                   };
    size_t n = strlen(text);

    if (n < 2 || n > 32) { return 0; }

    if (!strcmp(text, "IF") || !strcmp(text, "PING") || !strcmp(text, "PONG")
            || !strcmp(text, "TX") || !strcmp(text, "RX")) { return 1; }

    if (!strncmp(text, "MX", 2))
    { return n <= 16 && strspn(text + 2, "AB.-0123456789") == n - 2; }

    if (!strncmp(text, "OM", 2))
    { return strspn(text + 2, " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") == n - 2; }

    for (size_t i = 0; numeric[i]; ++i)
        if (!strncmp(text, numeric[i], 2))
        { return strspn(text + 2, "0123456789$XLH") == n - 2; }

    return 0;
}

static void trace_cat(struct k4_session *s, const char *direction,
                      const char *command, int result)
{
    const char *part = command;

    while (*part)
    {
        size_t n = strcspn(part, ";");
        char text[33];

        if (n <= 32)
        {
            memcpy(text, part, n);
            text[n] = 0;

            if (traceable_cat(text))
            {
                char key[4];
                key_of(text, key);
                int matched = s->pending && s->sent && !strcmp(s->expected, key);
                rig_debug(RIG_DEBUG_VERBOSE,
                          "K4 CAT t_ms=%lld %s %s; result=%d pending=%d sent=%d barrier=%d pings=%d matched=%d\n",
                          (long long)now_ms(), direction, text, result,
                          s->pending, s->sent, s->barrier, s->pong_deadline != 0, matched);
            }
        }

        part += n;

        if (*part == ';') { ++part; }
    }
}

static int cached_query(const char *command)
{
    static const char *queries[] = {"FA", "FB", "MD", "MD$", "DT", "DT$",
                                    "FT", "FR", "XT", "RT", "SB", "MX", "FX", "EM", "SN", "ID", "K4", NULL
                                   };

    for (size_t i = 0; queries[i]; ++i)
        if (!strcmp(command, queries[i])) { return 1; }

    return 0;
}

static void trace_routing_locked(struct k4_session *s, const char *stage,
                                 int rc,
                                 const char *reply)
{
    const char *values[] = {"<absent>", "<absent>", "<absent>"};
    const char *keys[] = {"SB", "MX", "FX"};

    for (size_t i = 0; i < s->cache_count; ++i)
        for (size_t j = 0; j < 3; ++j)
            if (!strcmp(s->cache[i].key, keys[j]))
            { values[j] = traceable_cat(s->cache[i].value) ? s->cache[i].value : "<invalid>"; }

    rig_debug(rc == RIG_OK ? RIG_DEBUG_VERBOSE : RIG_DEBUG_ERR,
              "K4 backend RX routing: stage=%s result=%d receiver=%s SB=%s MX=%s FX=%s cache=%zu reply=%s receive_stall_ms=%lld\n",
              stage, rc, s->config->receiver ? "Sub" : "Main", values[0], values[1],
              values[2],
              s->cache_count, reply && traceable_cat(reply) ? reply : "<none/invalid>",
              (long long)(now_ms() - s->last_receive));
}

static int validate_cat(const char *command, int udp, int *verified_setter)
{
    const char *p = command;
    int error = RIG_OK;

    while (*p)
    {
        /* Restrict this transport to understood non-keying CAT families. */
        static const char *allowed[] = {"FA", "FB", "MD", "DT", "BW", "FW",
                                        "FT", "FR", "IF", "RT", "XT", "RC", "RO", "RU", "RD", "AG", "RG",
                                        "GT", "PC", "OM", "SN", "RV", "ID", "K2", "K3", "K4", "EM",
                                        "SB", "MX", "FX", "BL", "TQ", "BN", "AP", "NB", "NR",
                                        "NT", "NA", "IS", "SH", "SL", "SM", "RM", "PO", "CP", "PR",
                                        "MG", "ML", "LI", "LO", "RA", "PA", "SQ", "KS", "PT",
                                        "AI", "PI", NULL
                                       };
        static const char *const exact[] =
        {
            "TS", "TM", "UP", "DN", "UPB", "DNB", "VX", "PS", "PS0", "LN", "LN0", "LN1",
            "AN", "AN1", "AN2", "AN3", "DV", "DV0", "DV1", "LK", "LK0", "LK1", NULL
        };
        size_t length = strcspn(p, ";");
        int allowed_token = 0;

        for (size_t i = 0; allowed[i]; ++i)
            if (!strncmp(p, allowed[i], 2)) { allowed_token = 1; break; }

        for (size_t i = 0; exact[i]; ++i)
        {
            if (strlen(exact[i]) == length && !memcmp(p, exact[i], length))
            {
                allowed_token = 1;
                break;
            }
        }

        if (!strncmp(p, "AI", 2) && p[2] && p[2] != ';'
                && (p[2] != '4' || (p[3] && p[3] != ';'))) { allowed_token = 0; }

        if (!allowed_token) { return -RIG_ECONF; }

        if (length > 2)
        {
            int frequency = !memcmp(p, "FA", 2) || !memcmp(p, "FB", 2);
            int split = !memcmp(p, "FT", 2);
            int receive = !memcmp(p, "FR", 2);

            if (frequency
                    && (length != 13 || strspn(p + 2, "0123456789") != 11))
            { return -RIG_EINVAL; }

            if ((split || receive) && (length != 3 || (p[2] != '0' && p[2] != '1')))
            { return -RIG_EINVAL; }

            if (udp && (frequency || split || receive)) { error = -RIG_ENAVAIL; }

            if (p == command && (!p[length] || !p[length + 1])
                    && (frequency || split))
            { *verified_setter = 1; }
        }

        while (*p && *p != ';')
        {
            if ((unsigned char) * p < 32 || (unsigned char) * p > 126)
            { return -RIG_ECONF; }

            ++p;
        }

        if (*p) { ++p; }
    }

    return error;
}

/* The worker owns the socket. Callers hold lock when changing stream lifetime. */
static void fail_locked(struct k4_session *s, int error)
{
    if (!s->error)
    {
        if (!s->stop || error != -RIG_ENAVAIL)
        {
            char command[33] = "<none>";

            if (s->pending)
            {
                size_t n = strlen(s->command);

                while (n && s->command[n - 1] == ';') { --n; }

                strcpy(command, "<redacted>");

                if (n < sizeof(command))
                {
                    char candidate[33];
                    memcpy(candidate, s->command, n);
                    candidate[n] = 0;

                    if (traceable_cat(candidate)) { strcpy(command, candidate); }
                }
            }

            const char *phase = !s->pending ? "idle" : s->sent ? "reply"
                                : s->barrier == 1 ? "prior-pong"
                                : s->barrier == 2 ? "barrier-pong" : "send";
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend session failed: error=%d authority=%d rx_required=%d pending=%d "
                      "command=%s phase=%s sent=%d barrier=%d pings=%d receive_age_ms=%lld\n",
                      error, s->authority, s->need_rx, s->pending, command, phase,
                      s->sent, s->barrier, s->pong_deadline != 0,
                      (long long)(now_ms() - s->last_receive));
        }

        s->error = error;
    }

    if (s == session(s->rig))
    {
        rig_comm_status_store(STATE(s->rig), RIG_COMM_STATUS_DISCONNECTED);
        STATE(s->rig)->comm_reason = error == -RIG_ETIMEOUT
                                     ? RIG_COMM_REASON_LINK_TIMEOUT : RIG_COMM_REASON_SOCKET_ERROR;
    }

    s->authority = 0;
    s->tx_confirmation = K4_TX_UNCONFIRMED;

    if (s->rx) { stream_mark_failed(s->rx, RIG_COMM_REASON_PEER_DISCONNECT); }

    if (s->tx) { stream_mark_failed(s->tx, RIG_COMM_REASON_PEER_DISCONNECT); }

    s->pending = 0;
    s->result = s->error;
    pthread_cond_broadcast(&s->changed);
}

static void expire_command_locked(struct k4_session *s)
{
    /* Only startup can retry this idempotent EM negotiation. Failure of the
     * final attempt closes the association before any client CAT request. */
    if (s->awaiting_udp_em)
    {
        s->pending = 0;
        s->result = s->response[0] ? -RIG_EPROTO : -RIG_ETIMEOUT;
        pthread_cond_broadcast(&s->changed);
        return;
    }

    if (s->sent) { fail_locked(s, -RIG_ETIMEOUT); return; }

    rig_debug(RIG_DEBUG_ERR,
              "K4 backend session CAT not submitted: stall_ms=%d; session retained\n",
              K4_TIMEOUT_MS);
    s->pending = 0;
    s->result = -RIG_ETIMEOUT;
    pthread_cond_broadcast(&s->changed);
}

static int socket_wait(k4_socket_t fd, short events, int64_t deadline)
{
    k4_pollfd_t p = {fd, events, 0};

    for (;;)
    {
        int64_t left = deadline - now_ms();

        if (left <= 0) { return -RIG_ETIMEOUT; }

        int rc = k4_poll(&p, 1, (int)left);

        if (rc < 0 && k4_sock_errno() == EINTR) { continue; }

        if (rc <= 0) { return rc ? -RIG_EIO : -RIG_ETIMEOUT; }

        if (p.revents & events) { return RIG_OK; }

        return -RIG_EIO;
    }
}

enum k4_tls_operation { K4_TLS_CONNECT, K4_TLS_READ, K4_TLS_WRITE, K4_TLS_SHUTDOWN };

/* OpenSSL's socket BIO cannot use MSG_NOSIGNAL. Preserve the caller's signal
 * policy and any pre-existing pending SIGPIPE while consuming only a signal
 * generated by this operation. */
static int tls_io(struct k4_session *s, enum k4_tls_operation operation,
                  const void *buffer, int size)
{
#if defined(SIGPIPE) && !defined(SO_NOSIGPIPE)
    sigset_t blocked, previous, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    int error = pthread_sigmask(SIG_BLOCK, &blocked, &previous);

    if (error)
    {
        errno = error;
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend session: TLS SIGPIPE guard failed error=%d stall_ms=0\n", error);
        return -1;
    }

    sigpending(&pending);
    int was_pending = sigismember(&pending, SIGPIPE);
#endif
    int result = operation == K4_TLS_CONNECT ? SSL_connect(s->ssl)
                 : operation == K4_TLS_READ ? SSL_read(s->ssl, (void *)buffer, size)
                 : operation == K4_TLS_WRITE ? SSL_write(s->ssl, buffer, size)
                 : SSL_shutdown(s->ssl);
#if defined(SIGPIPE) && !defined(SO_NOSIGPIPE)
    int saved_errno = errno;

    if (!was_pending)
    {
        struct timespec zero = {0, 0};

        while (sigtimedwait(&blocked, NULL, &zero) < 0 && errno == EINTR) {}
    }

    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    errno = saved_errno;
#endif
    return result;
}

static int send_bytes(struct k4_session *s, const unsigned char *data,
                      size_t size)
{
    int64_t deadline = now_ms() + 500;

    while (size)
    {
        int n, wait_for = POLLOUT;

        if (s->ssl)
        {
            n = tls_io(s, K4_TLS_WRITE, data, (int)size);

            if (n <= 0)
            {
                int e = SSL_get_error(s->ssl, n);

                if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) { return -RIG_EIO; }

                wait_for = e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
            }
        }
        else
        {
            n = k4_send(s->fd, data, size);

            if (n <= 0 && !k4_sock_wouldblock(k4_sock_errno())) { return -RIG_EIO; }
        }

        if (n > 0)
        {
            if (!s->ssl) { s->plain_bytes_sent += (size_t)n; }

            data += n;
            size -= n;
        }
        else
        {
            int rc = socket_wait(s->fd, wait_for, deadline);

            if (rc != RIG_OK) { return rc; }
        }
    }

    return RIG_OK;
}

static int send_frame(struct k4_session *s, const unsigned char *payload,
                      size_t size)
{
    if (s->udp) { return send_bytes(s, payload, size); }

    unsigned char frame[4 * K4_TX_SAMPLES + 32];

    if (size + 12 > sizeof(frame)) { return -RIG_EINVAL; }

    memcpy(frame, "\xfe\xfd\xfc\xfb", 4);
    frame[4] = (unsigned char)(size >> 24);
    frame[5] = (unsigned char)(size >> 16);
    frame[6] = (unsigned char)(size >> 8);
    frame[7] = (unsigned char)size;
    memcpy(frame + 8, payload, size);
    memcpy(frame + 8 + size, "\xfb\xfc\xfd\xfe", 4);
    return send_bytes(s, frame, size + 12);
}

static int send_cat(struct k4_session *s, const char *command)
{
    unsigned char payload[K4_CAT_MAX + 4] = {0, 0, 0};
    size_t n = strlen(command);

    if (n >= K4_CAT_MAX) { return -RIG_EINVAL; }

    memcpy(payload + 3, command, n);

    if (!n || command[n - 1] != ';') { payload[3 + n++] = ';'; }

    int rc = send_frame(s, payload, n + 3);
    trace_cat(s, "SEND", command, rc);
    return rc;
}

static int send_ping_locked(struct k4_session *s)
{
    int rc = send_cat(s, "PING");

    if (rc == RIG_OK)
    {
        s->last_ping = now_ms();

        if (!s->udp) { s->pong_deadline = s->last_ping + K4_LIVENESS_MS; }
    }

    return rc;
}

static void tx_drop_locked(struct k4_session *s, size_t samples,
                           uint64_t sample_index);

static void begin_tx_recovery_locked(struct k4_session *s)
{
    /* Recovery issues RX outside the public PTT setter. */
    rig_invalidate_cache_ptt(s->rig);
    rig_invalidate_cache_vfo(s->rig);
    s->authority = 0;
    s->tx_confirmation = K4_TX_UNCONFIRMED;
    ++s->generation;

    if (s->tx)
    {
        stream_mark_failed(s->tx, RIG_COMM_REASON_NONE);
        size_t pending = stream_ringbuf_available(&s->tx->ringbuf);
        size_t pending_samples = s->tx->frame_bytes
                                 ? pending / (size_t)s->tx->frame_bytes : 0;

        if (pending_samples)
        {
            tx_drop_locked(s, pending_samples, s->tx_retired_samples);
            s->tx_retired_samples += pending_samples;
        }

        stream_ringbuf_reset(&s->tx->ringbuf);
    }

    s->next_audio = 0;
#ifdef HAVE_K4_OPUS

    if (s->tx_opus) { opus_encoder_ctl(s->tx_opus, OPUS_RESET_STATE); }

#endif
    s->need_rx = 1;
    s->tx_recovery = K4_RECOVERY_RX;
    s->recovery_deadline = now_ms() + K4_TIMEOUT_MS;
    s->recovery_next_query = 0;
    pthread_cond_broadcast(&s->changed);
}

static int report_radio_error(struct k4_session *s, const char *cat)
{
    if (strncmp(cat, "ER", 2)) { return 0; }

    const char *end = cat + 2;
    unsigned code = 0;

    while (*end >= '0' && *end <= '9')
    {
        if (end - cat == 5) { return 0; }

        code = code * 10 + (unsigned)(*end++ - '0');
    }

    size_t digits = (size_t)(end - cat - 2);

    if (!digits || (*end && *end != ':')) { return 0; }

    /* ER0/ER1 without detail are reporting-mode replies, not error events. */
    if (digits == 1 && code <= 1 && !*end) { return 0; }

    const char *description = code == 1 ?
                              "VFO B band exceeds the RX/TX low-pass filter range"
                              : code == 4 ? "VFO B frequency exceeds the RX/TX low-pass filter range"
                              : "radio reported an error";

    /* The CAT parser bounds the report and rejects nonprintable detail bytes. */
    if (*end == ':' && end[1]) { description = end + 1; }

    rig_debug(RIG_DEBUG_ERR,
              "K4 backend session asynchronous radio error ER%02u: %s; not correlated to a command receive_stall_ms=%lld\n",
              code, description, (long long)(now_ms() - s->last_receive));
    return 1;
}

/* The K4 reports SB3 when the enabled sub receiver's mini-pan is active. */
static int sub_receiver_enabled(const char *report)
{
    if (!strcmp(report, "SB0")) { return 0; }

    if (!strcmp(report, "SB1") || !strcmp(report, "SB3")) { return 1; }

    return -1;
}

static void check_route_report(struct k4_session *s, const char *key,
                               const char *value)
{
    if (s->rx && ((!strcmp(key, "MX") && s->rx_sub_enabled
                   && strcmp(value, "MXA.B"))
                  || (!strcmp(key, "SB") && sub_receiver_enabled(value) != s->rx_sub_enabled)
                  || (!strcmp(key, "FX") && !s->rx_sub_enabled && strcmp(value, "FX0"))
                  || (!strcmp(key, "DV") && !strcmp(value, "DV1") && !s->rx_sub_enabled)))
    {
        s->rx_route_valid = 0;
        stream_mark_failed(s->rx, RIG_COMM_REASON_NONE);
        trace_routing_locked(s, "unsolicited change", -RIG_ECONF, value);
    }
}

/* RDY reports many unrelated families; reserve cache space for consumed state. */
static void cache_report(struct k4_session *s, const char *key, const char *value,
                         int invalidate_only)
{
    size_t i;

    for (i = 0; i < s->cache_count; ++i)
        if (!strcmp(s->cache[i].key, key)) { break; }

    if (invalidate_only)
    {
        if (i < s->cache_count)
        {
            char *cached = s->cache[i].value;
            int changed = !strcmp(key, "SB")
                          ? sub_receiver_enabled(cached) != sub_receiver_enabled(value)
                          : strcmp(cached, value) != 0;

            if (changed) { cached[0] = 0; }
        }

        return;
    }

    if (i < sizeof(s->cache) / sizeof(s->cache[0]))
    {
        if (i == s->cache_count) { ++s->cache_count; }

        strcpy(s->cache[i].key, key);
        strcpy(s->cache[i].value, value);
    }
}

static void ingest_cat(struct k4_session *s)
{
    char key[4];
    s->cat[s->cat_len] = 0;

    if (report_radio_error(s, s->cat))
    {
        if (s->observing_setter) { s->setter_error = 1; }

        if (s->pending && s->retained) { s->retained_error = 1; }

        return;
    }

    if (strchr(s->cat, '?'))
    {
        if (s->tx_recovery == K4_RECOVERY_TQ
                && (!strcmp(s->cat, "TQX?") || !strcmp(s->cat, "?")))
        { fail_locked(s, -RIG_ERJCTED); return; }

        size_t n = strlen(s->command);

        while (n && s->command[n - 1] == ';') { --n; }

        int echoed = s->cat_len == n + 1 && s->cat[n] == '?'
                     && !memcmp(s->cat, s->command, n);
        /* A bare rejection has no identity; only a fenced, sent query can own it. */
        int bare = s->cat_len == 1 && s->barrier == 3;

        if (s->pending && s->sent && s->expected[0] && (echoed || bare))
        {
            s->pending = 0;
            s->result = -RIG_ERJCTED;
            pthread_cond_broadcast(&s->changed);
        }

        return;
    }

    if (s->cat_len < 2) { return; }

    trace_cat(s, "RECV", s->cat, RIG_OK);

    if (!strcmp(s->cat, "PONG"))
    {
        if (!s->pong_deadline) { return; }

        if (now_ms() >= s->pong_deadline)
        {
            fail_locked(s, -RIG_ETIMEOUT);
            return;
        }

        s->pong_deadline = 0;

        if (s->barrier == 2) { s->barrier = 3; }

        if (s->pending && s->retained == 3)
        {
            s->pending = 0;
            s->result = RIG_OK;
            pthread_cond_broadcast(&s->changed);
        }

        return;
    }

    key_of(s->cat, key);

    if (s->tx_recovery == K4_RECOVERY_TQ && !strcmp(key, "TQ"))
    {
        if (!strcmp(s->cat, "TQ0"))
        {
            s->tx_recovery = K4_RECOVERY_NONE;
            s->need_rx = 0;
            pthread_cond_broadcast(&s->changed);
            rig_debug(RIG_DEBUG_VERBOSE, "K4 backend TX recovery: RX confirmed\n");
        }
        else if (!strcmp(s->cat, "TQ1"))
        {
            s->tx_recovery = K4_RECOVERY_QUIET;
            s->recovery_next_query = now_ms() + 10;
        }
        else { fail_locked(s, -RIG_EPROTO); }

        return;
    }

    if ((!strcmp(s->cat, "TQ0") || !strcmp(s->cat, "RX"))
            && (s->authority || s->tx_confirmation == K4_TX_OBSERVED))
    {
        begin_tx_recovery_locked(s);
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX aborted: radio reported RX; audio authority revoked receive_stall_ms=%lld\n",
                  (long long)(now_ms() - s->last_receive));
    }

    /* Fence a later RX in the same parsed batch before the ON caller can wake. */
    if (s->tx_confirmation == K4_TX_CONFIRMING && !strcmp(s->cat, "TQ1")
            && s->pending && s->sent && !strcmp(s->command, "TQX")
            && !strcmp(s->expected, "TQ")) { s->tx_confirmation = K4_TX_OBSERVED; }

    int route = !strcmp(key, "MX") || !strcmp(key, "SB") || !strcmp(key, "FX");

    if (cached_query(key) && (!route || s->separate_audio))
    { cache_report(s, key, s->cat, 0); }

    if (s->pending && s->sent && !strcmp(s->expected, key))
    {
        strcpy(s->response, s->cat);

        if (s->retained)
        {
            if (s->retained == 1) { s->retained = 2; }
        }
        else if (!s->awaiting_udp_em)
        {
            s->pending = 0;
            s->result = RIG_OK;
            pthread_cond_broadcast(&s->changed);
        }
    }

    if (route)
    {
        struct k4_session *control = session(s->rig);
        struct k4_session *audio = audio_session(control);

        if (audio != s) { pthread_mutex_lock(&audio->lock); }

        /* Only the ordered peer establishes a mixed RX route. Either peer
         * can revoke it between verification and stream publication. */
        cache_report(audio, key, s->cat, s->udp && audio != control);
        check_route_report(audio, key, s->cat);

        if (audio != s) { pthread_mutex_unlock(&audio->lock); }
    }
    else if (!strcmp(s->cat, "DV1"))
    {
        struct k4_session *control = session(s->rig);
        struct k4_session *audio = audio_session(control);

        if (audio != s) { pthread_mutex_lock(&audio->lock); }

        cache_report(audio, "SB", "SB1", 1);
        check_route_report(audio, "DV", s->cat);

        if (audio != s) { pthread_mutex_unlock(&audio->lock); }
    }
}

static int payload_error(struct k4_session *s, const char *reason,
                         const unsigned char *p, size_t n)
{
    int type = n > 0 ? p[0] : -1;
    int version = n > 1 ? p[1] : -1;
    int encoding = type == 1 && n > 3 ? p[3] : -1;
    int samples = type == 1 && n > 5 ? p[4] | ((unsigned)p[5] << 8) : -1;
    int rate = type == 1 && version == 1 && n > 6 ? p[6] : -1;
    rig_debug(RIG_DEBUG_ERR,
              "K4 backend session payload rejected: %s length=%zu type=%d version=%d encoding=%d samples=%d rate=%d receive_stall_ms=%lld\n",
              reason, n, type, version, encoding, samples, rate,
              (long long)(now_ms() - s->last_receive));
    return -RIG_EPROTO;
}

static void rx_anchor_locked(struct k4_session *s, uint8_t flags)
{
    struct rig_stream_time_anchor anchor = {0};
    anchor.sample_index = s->rx_position;
    stream_time_now(&anchor.seconds, &anchor.picoseconds);
    anchor.source = RIG_STREAM_TIME_SRC_HOST;
    anchor.accuracy = RIG_STREAM_TIME_ACC_MS;
    anchor.flags = flags;
    rig_stream_push_time_anchor(s->rx, &anchor);
    s->rx_last_anchor = now_ms();
}

static int payload_locked(struct k4_session *s, const unsigned char *p,
                          size_t n)
{
    if (n < 3) { return payload_error(s, "short header", p, n); }

    if (p[0] == 0)
    {
        if (p[1] != 0) { return payload_error(s, "CAT version", p, n); }

        for (size_t i = 3; i < n; ++i)
        {
            if (p[i] == ';')
            {
                if (s->cat_overflow)
                {
                    rig_debug(RIG_DEBUG_WARN,
                              "K4 backend: skipped oversized CAT token (%zu bytes)\n",
                              s->cat_len);
                    s->cat_overflow = 0;
                }
                else
                {
                    ingest_cat(s);
                }

                s->cat_len = 0;
            }
            else
            {
                if (p[i] < 32 || p[i] > 126)
                { return payload_error(s, "CAT character", p, n); }

                if (s->cat_len + 1 < sizeof(s->cat))
                {
                    s->cat[s->cat_len++] = (char)p[i];
                }
                else
                {
                    s->cat_overflow = 1;
                    ++s->cat_len;

                    if (s->cat_len > K4_FRAME_MAX)
                    { return payload_error(s, "CAT length", p, n); }
                }
            }
        }

        /* Coalesced reports may include the RDY snapshot before the readback. */
        if (s->awaiting_udp_em && s->pending && s->sent
                && strlen(s->response) == 3
                && s->response[2] == '0' + s->config->encode_mode)
        {
            s->pending = 0;
            s->result = RIG_OK;
            pthread_cond_broadcast(&s->changed);
        }

        return RIG_OK;
    }

    if (p[0] == 1)
    {
        /* A mixed connection still receives multiplexed audio on the control link. */
        if (s->separate_audio) { return RIG_OK; }

        size_t h = p[1] == 0 ? 6 : 7;

        if (p[1] > 1 || n < h || (p[1] == 1 && p[6] != 0))
        { return payload_error(s, "audio header", p, n); }

        unsigned count = p[4] | ((unsigned)p[5] << 8);

        if (!count || count > 12000) { return payload_error(s, "audio sample count", p, n); }

        unsigned char diff = (unsigned char)(p[2] - s->rx_sequence);

        if (s->udp && s->rx_sequence_valid && (diff == 0 || diff >= 128))
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "K4 backend UDP RX duplicate/late audio packet dropped: seq=%u expected_after=%u\n",
                      (unsigned)p[2], (unsigned)s->rx_sequence);
            return RIG_OK;
        }

        if (p[3] == 0 || p[3] == 1)
        {
            size_t sample_bytes = p[3] == 0 ? 8 : 4;

            if (n != h + count * sample_bytes) { return payload_error(s, "PCM byte count", p, n); }
        }
        else if (p[3] == 2 || p[3] == 3)
        {
            if (n <= h || n - h > 4096) { return payload_error(s, "Opus payload length", p, n); }
        }
        else
        {
            return payload_error(s, "unknown RX encoding", p, n);
        }

        if (p[3] != (unsigned char)s->config->encode_mode)
        {
            if (!s->rx) { return RIG_OK; }

            if (!s->udp || s->rx_sequence_valid)
            { return payload_error(s, "active RX encoding", p, n); }

            if (!s->rx_encoding_deadline)
            { s->rx_encoding_deadline = now_ms() + K4_TIMEOUT_MS; }

            return RIG_OK;
        }

        if (s->rx_encoding_deadline && now_ms() >= s->rx_encoding_deadline)
        { return payload_error(s, "negotiated RX encoding did not arrive", p, n); }

        s->rx_encoding_deadline = 0;

#ifndef HAVE_K4_OPUS
        if (p[3] >= 2) { return payload_error(s, "Opus support disabled", p, n); }
#endif

        if (s->rx && s->rx_route_valid && !s->rx->paused)
        {
            int64_t received = now_ms();

            if (s->rx_sequence_valid)
            {
                unsigned missing = (unsigned char)(diff - 1);
                /* A full counter cycle, a reverse jump, or changing geometry
                 * cannot establish the number of missing samples. */
                int ambiguous = received - s->rx_last_packet >=
                                (int64_t)256 * s->rx_count * 1000 / 12000;

                if (missing || ambiguous)
                {
                    uint64_t gap = !ambiguous && missing < 128 && count == s->rx_count
                                   ? (uint64_t)missing * count : 0;
                    stream_fill_gap(s->rx, gap, RIG_STREAM_DROP_GAP);
                    s->rx_position += gap;
                    rx_anchor_locked(s, RIG_STREAM_TIME_FLAG_DISCONTINUITY);
#ifdef HAVE_K4_OPUS

                    if (p[3] >= 2 && s->rx_opus && (gap == 0 || missing >= 4))
                    { opus_decoder_ctl(s->rx_opus, OPUS_RESET_STATE); }

#endif
                    rig_debug(RIG_DEBUG_WARN,
                              "K4 backend RX sequence gap: missing=%u samples=%llu receive_stall_ms=%lld unsized=%d\n",
                              missing, (unsigned long long)gap,
                              (long long)(received - s->rx_last_packet), gap == 0);
                }
            }

            unsigned delivered = count;
#ifdef HAVE_K4_OPUS

            if (p[3] == 2)
            {
                if (!s->rx_opus) { return -RIG_EIO; }

                int decoded = opus_decode(s->rx_opus, p + h, (opus_int32)(n - h),
                                          s->rx_opus_s16, 2880, 0);

                if (decoded <= 0 || decoded > 2880)
                { return payload_error(s, "Opus RX decode failed", p, n); }

                delivered = (unsigned)decoded;

                for (unsigned i = 0; i < delivered; ++i)
                { s->rx_pcm_s16[i] = s->rx_opus_s16[i * 2 + s->config->receiver]; }

                stream_backend_write(s->rx, s->rx_pcm_s16,
                                     delivered * sizeof(s->rx_pcm_s16[0]));
            }
            else if (p[3] == 3)
            {
                if (!s->rx_opus) { return -RIG_EIO; }

                int decoded = opus_decode_float(s->rx_opus, p + h, (opus_int32)(n - h),
                                                s->rx_opus_f32, 2880, 0);

                if (decoded <= 0 || decoded > 2880)
                { return payload_error(s, "Opus RX decode failed", p, n); }

                delivered = (unsigned)decoded;

                for (unsigned i = 0; i < delivered; ++i)
                { s->rx_pcm_f32[i] = s->rx_opus_f32[i * 2 + s->config->receiver]; }

                stream_backend_write(s->rx, s->rx_pcm_f32,
                                     delivered * sizeof(s->rx_pcm_f32[0]));
            }
            else
#endif
                if (p[3] == 0)
                {
                    for (unsigned i = 0; i < count; ++i)
                    {
                        size_t j = h + i * 8 + (size_t)s->config->receiver * 4;
                        uint32_t u = (uint32_t)p[j] | ((uint32_t)p[j + 1] << 8)
                                     | ((uint32_t)p[j + 2] << 16) | ((uint32_t)p[j + 3] << 24);
                        int32_t sample = (int32_t)u;
                        s->rx_pcm_f32[i] = (float)sample / 8388608.0f;
                    }

                    stream_backend_write(s->rx, s->rx_pcm_f32,
                                         count * sizeof(s->rx_pcm_f32[0]));
                }
                else
                {
                    for (unsigned i = 0; i < count; ++i)
                    {
                        size_t j = h + i * 4 + s->config->receiver * 2;
                        s->rx_pcm_s16[i] = (int16_t)(p[j] | ((unsigned)p[j + 1] << 8));
                    }

                    stream_backend_write(s->rx, s->rx_pcm_s16,
                                         count * sizeof(s->rx_pcm_s16[0]));
                }

            s->rx_sequence_valid = 1;
            s->rx_sequence = p[2];
            s->rx_count = delivered;
            s->rx_last_packet = received;
            s->rx_position += delivered;

            if (!s->rx_last_anchor || received - s->rx_last_anchor >= 1000)
            { rx_anchor_locked(s, 0); }
        }

        return RIG_OK;
    }

    if (p[0] == 2 || p[0] == 3) { return RIG_OK; }

    return payload_error(s, "unknown payload type", p, n);
}

static int parse_locked(struct k4_session *s)
{
    while (s->input_len >= 8)
    {
        const unsigned char *p = s->input;
        size_t n = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16)
                   | ((uint32_t)p[6] << 8) | p[7];

        if (memcmp(p, "\xfe\xfd\xfc\xfb", 4) || n < 3 || n > K4_FRAME_MAX)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend session frame rejected: start_marker_valid=%d declared_length=%zu buffered=%zu receive_stall_ms=%lld\n",
                      !memcmp(p, "\xfe\xfd\xfc\xfb", 4), n, s->input_len,
                      (long long)(now_ms() - s->last_receive));
            return -RIG_EPROTO;
        }

        if (s->input_len < n + 12) { return RIG_OK; }

        if (memcmp(p + 8 + n, "\xfb\xfc\xfd\xfe", 4))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend session frame rejected: end marker declared_length=%zu buffered=%zu receive_stall_ms=%lld\n",
                      n, s->input_len, (long long)(now_ms() - s->last_receive));
            return -RIG_EPROTO;
        }

        int rc = payload_locked(s, p + 8, n);

        if (rc != RIG_OK) { return rc; }

        s->last_receive = now_ms();
        s->input_len -= n + 12;
        memmove(s->input, s->input + n + 12, s->input_len);
    }

    return RIG_OK;
}

static int receive_locked(struct k4_session *s, int *more)
{
    if (more) { *more = 0; }

    if (s->udp)
    {
        for (int pkt = 0; pkt < 16; ++pkt)
        {
            int n = tls_io(s, K4_TLS_READ, s->input, (int)sizeof(s->input));

            if (n <= 0)
            {
                int e = SSL_get_error(s->ssl, n);
                return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE
                       ? RIG_OK : -RIG_EIO;
            }

            int rc = payload_locked(s, s->input, (size_t)n);

            if (rc != RIG_OK) { return rc; }

            s->last_receive = now_ms();
        }

        if (more) { *more = 1; }

        return RIG_OK;
    }

    if (s->ssl)
    {
        for (int reads = 0; reads < 16; ++reads)
        {
            size_t available = sizeof(s->input) - s->input_len;

            if (!available) { return -RIG_EPROTO; }

            int n = tls_io(s, K4_TLS_READ, s->input + s->input_len, (int)available);

            if (n <= 0)
            {
                int e = SSL_get_error(s->ssl, n);
                return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE
                       ? RIG_OK : -RIG_EIO;
            }

            s->input_len += (size_t)n;
            int rc = parse_locked(s);

            if (rc != RIG_OK || s->error || s->stop) { return rc; }

            if (!SSL_pending(s->ssl) && !SSL_has_pending(s->ssl)) { return RIG_OK; }
        }

        if (more && SSL_pending(s->ssl) > 0) { *more = 1; }

        return RIG_OK;
    }

    size_t available = sizeof(s->input) - s->input_len;

    if (!available) { return -RIG_EPROTO; }

    int n = k4_recv(s->fd, s->input + s->input_len, available);

    if (n == 0) { return -RIG_EIO; }

    if (n < 0)
    {
        return k4_sock_wouldblock(k4_sock_errno())
               ? RIG_OK : -RIG_EIO;
    }

    s->input_len += (size_t)n;
    return parse_locked(s);
}

#ifdef _WIN32
int k4_network_tcp_queued(uintptr_t socket, uint64_t submitted,
                          uint64_t *retransmitted, int *queued)
{
#ifdef SIO_TCP_INFO
    TCP_INFO_v0 info;
    DWORD version = 0, length;

    if (WSAIoctl((SOCKET)socket, SIO_TCP_INFO, &version, sizeof(version),
                 &info, sizeof(info), &length, NULL, NULL) == SOCKET_ERROR)
    {
        int error = WSAGetLastError();
        return error == WSAEOPNOTSUPP || error == WSAEINVAL || error == WSAENOPROTOOPT
               ? -RIG_ENAVAIL : -RIG_EIO;
    }

    if (length != sizeof(info)) { return -RIG_EIO; }

    /* Extend the 32-bit retransmit counter across wraps. BytesInFlight
     * has already left the host, regardless of the radio's ACK latency. */
    *retransmitted += (uint32_t)(info.BytesRetrans - (uint32_t) * retransmitted);
    return k4_tcp_unsent(submitted, info.BytesOut, *retransmitted, queued);
#else
    (void)socket; (void)submitted; (void)retransmitted; (void)queued;
    return -RIG_ENAVAIL;
#endif
}

#endif

static uint64_t socket_bytes_sent(struct k4_session *s)
{
    return s->ssl ? BIO_number_written(SSL_get_wbio(s->ssl)) : s->plain_bytes_sent;
}

static int socket_queued(struct k4_session *s, int *queued)
{
    if (s->udp) { *queued = 0; return RIG_OK; }

#ifdef _WIN32
    return k4_network_tcp_queued((uintptr_t)s->fd, socket_bytes_sent(s),
                                 &s->tcp_retransmitted, queued);
#elif defined(__APPLE__) && defined(TCP_CONNECTION_INFO)
    struct tcp_connection_info info;
    socklen_t length = sizeof(info);
    if (getsockopt(s->fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length))
    {
        return errno == ENOPROTOOPT ? -RIG_ENAVAIL : -RIG_EIO;
    }
    if (length < offsetof(struct tcp_connection_info, tcpi_txretransmitbytes)
            + sizeof(info.tcpi_txretransmitbytes)) { return -RIG_ENAVAIL; }
    return k4_tcp_unsent(socket_bytes_sent(s), info.tcpi_txbytes,
                         info.tcpi_txretransmitbytes, queued);
#elif defined(SIOCOUTQNSD)
    if (ioctl(s->fd, SIOCOUTQNSD, queued) == 0) { return RIG_OK; }
    return errno == ENOTTY || errno == EINVAL ? -RIG_ENAVAIL : -RIG_EIO;
#else
    (void)s; (void)queued;
    return -RIG_ENAVAIL;
#endif
}

static int socket_writable(struct k4_session *s)
{
    k4_pollfd_t descriptor = {s->fd, POLLOUT, 0};
    return k4_poll(&descriptor, 1, 0) > 0 && (descriptor.revents & POLLOUT);
}

static int opus_backlog_ms(struct k4_session *s, int queued)
{
    return k4_opus_backlog_ms(&s->opus_backlog, socket_bytes_sent(s), queued);
}

static void tx_drop_locked(struct k4_session *s, size_t samples,
                           uint64_t sample_index)
{
    struct rig_stream_write_status event = {0};
    event.event = RIG_STREAM_WRITE_EVENT_OVERRUN;
    event.sample_index = sample_index;
    event.dropped_samples = (uint32_t)samples;
    pthread_mutex_lock(&s->tx->ringbuf.lock);
    ++s->tx->ringbuf.overrun_count;
    s->tx->dropped_samples_overrun += event.dropped_samples;
    pthread_mutex_unlock(&s->tx->ringbuf.lock);
    stream_record_write_status(s->tx, &event, 0);
    s->tx_dropped_samples += samples;
    pthread_cond_broadcast(&s->changed);
}

static int audio_lead_expired_locked(struct k4_session *s)
{
    if (!s->audio_lead_deadline_ms || now_ms() < s->audio_lead_deadline_ms)
    { return RIG_OK; }

    /* SSL may have emitted part of a record even when its API accepted no
     * application bytes. An attempted WANT record cannot be discarded. */
    if (s->audio_write_attempted && (s->ssl || s->audio_wire_offset))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend: incomplete buffered TX record deadline exhausted\n");
        return -RIG_ETIMEOUT;
    }

    tx_drop_locked(s, s->audio_pcm_samples, s->audio_start_index);
    s->audio_wire_size = s->audio_wire_offset = 0;
    s->audio_lead_deadline_ms = 0;
    rig_debug(RIG_DEBUG_ERR,
              "K4 backend: unsent buffered TX record deadline exhausted\n");
    begin_tx_recovery_locked(s);
    return RIG_OK;
}

/* A WANT retry owns this immutable record until completion, including after
 * authority is revoked. Replacing its bytes would corrupt the shared TLS/CAT
 * connection. No second record starts until this one has completed. */
static int audio_write_locked(struct k4_session *s)
{
    if (!s->audio_wire_size) { return RIG_OK; }

    int expired = audio_lead_expired_locked(s);

    if (expired != RIG_OK || !s->audio_wire_size) { return expired; }

    int n;
    size_t left = s->audio_wire_size - s->audio_wire_offset;
    unsigned char *data = s->audio_wire + s->audio_wire_offset;

    if (!s->audio_write_attempted)
    {
        s->audio_write_attempted = 1;
        s->audio_attempt_ms = now_ms();
    }

    if (s->ssl)
    {
        n = tls_io(s, K4_TLS_WRITE, data, (int)left);

        if (n <= 0)
        {
            int error = SSL_get_error(s->ssl, n);

            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) { return -RIG_EIO; }
        }
    }
    else
    {
        n = k4_send(s->fd, data, left);

        if (n <= 0 && !k4_sock_wouldblock(k4_sock_errno())) { return -RIG_EIO; }
    }

    if (n > 0)
    {
        if (!s->ssl) { s->plain_bytes_sent += (size_t)n; }

        s->audio_wire_offset += (size_t)n;
        stream_tx_lead_admitted(&s->tx_lead, s->audio_attempt_ms);
    }

    if (s->audio_wire_offset == s->audio_wire_size)
    {
        if (s->config->encode_mode >= 2)
        {
            k4_opus_backlog_push(&s->opus_backlog, socket_bytes_sent(s));
        }

        s->tx_sent_samples += s->audio_pcm_samples;
        s->audio_wire_size = s->audio_wire_offset = 0;
        pthread_cond_broadcast(&s->changed);

        /* Host scheduling can delay completion after kernel acceptance. Fail
         * TX conservatively without claiming loss or invalidating CAT framing. */
        if (s->audio_lead_deadline_ms && now_ms() >= s->audio_lead_deadline_ms)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend: uncertain buffered TX send completion deadline\n");
            begin_tx_recovery_locked(s);
        }

        s->audio_lead_deadline_ms = 0;
    }
    else if (audio_lead_expired_locked(s) != RIG_OK) { return -RIG_ETIMEOUT; }
    else if (now_ms() - s->audio_write_started >= s->config->record_ms)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend session: incomplete audio record stall_ms=%lld; connection cannot be reused\n",
                  (long long)(now_ms() - s->audio_write_started));
        return -RIG_ETIMEOUT;
    }

    return RIG_OK;
}

static int tx_locked(struct k4_session *s)
{
    struct rig_stream *tx = s->tx;

    if (!tx || !s->authority || tx->paused) { return RIG_OK; }

    int64_t now = now_ms();

    if (s->tx_stalled_since && now - s->tx_stalled_since >= s->config->tx_stall_ms)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX aborted: stall_ms=%lld budget_ms=%d; requesting RX\n",
                  (long long)(now - s->tx_stalled_since), s->config->tx_stall_ms);
        begin_tx_recovery_locked(s);
        return RIG_OK;
    }

    if (s->tx_lead.lead_ms && s->audio_wire_size) { return RIG_OK; }

    if (!s->tx_lead.lead_ms && s->next_audio && now < s->next_audio) { return RIG_OK; }

    int queued = 0;
    int rc = socket_queued(s, &queued);

    if (rc != RIG_OK) { return rc; }

    size_t budget = (size_t)s->config->tx_backlog_ms * tx_bytes_per_ms(s);
    size_t frame_bytes = (size_t)tx->frame_bytes;
    size_t max_bytes = K4_TX_SAMPLES * frame_bytes;
    int is_opus = s->config->encode_mode >= 2;

    for (int frame = 0; frame < (s->tx_lead.lead_ms ? 16 : 256); ++frame)
    {
        union
        {
            int16_t s16[K4_TX_SAMPLES * 2];
            float f32[K4_TX_SAMPLES * 2];
            unsigned char raw[K4_TX_SAMPLES * 8];
        } pcm;

        pthread_mutex_lock(&tx->ringbuf.lock);
        size_t count = tx->ringbuf.count;

        if (tx->ringbuf.closing || tx->ringbuf.failed) { count = 0; }

        if (count > max_bytes) { count = max_bytes; }

        count -= count % frame_bytes;

        struct rig_stream_tx_target boundary;

        while (stream_pop_tx_target_locked(tx, s->tx_retired_samples, &boundary))
        {
            s->tx_new_burst = 1;

            if (!s->audio_wire_size) { s->tx_stalled_since = 0; }
        }

        const struct rig_stream_tx_target *end = stream_peek_tx_target_locked(tx);
        int at_end = end
                     && end->sample_index - s->tx_retired_samples <= count / frame_bytes;

        if (at_end) { count = (size_t)(end->sample_index - s->tx_retired_samples) * frame_bytes; }

        if (!count || (is_opus && count < max_bytes && !at_end)
                || (s->tx_new_burst && s->audio_wire_size))
        {
            pthread_mutex_unlock(&tx->ringbuf.lock);
            break;
        }

        /* A finished burst can be followed by an arbitrary application pause.
         * Adjacent bursts still share the wire clock, including Opus padding. */
        if (s->tx_new_burst && now >= s->next_audio)
        {
            int lead_ms = s->tx_lead.lead_ms;
            memset(&s->tx_lead, 0, sizeof(s->tx_lead));
            s->tx_lead.lead_ms = lead_ms;
            s->next_audio = 0;
        }

        s->tx_new_burst = 0;
        unsigned samples = (unsigned)(count / frame_bytes);
        unsigned wire_samples = is_opus ? K4_TX_SAMPLES : samples;
        size_t est_wire = count + 19 + K4_TLS_RECORD_OVERHEAD;
        int backlog_full = is_opus
                           ? opus_backlog_ms(s, queued) + K4_TX_FRAME_MS > s->config->tx_backlog_ms
                           : (size_t)queued + est_wire > budget;

        if (s->tx_lead.lead_ms)
        {
            now = now_ms();
            int64_t wait = stream_tx_lead_wait_range(&s->tx_lead, now, 12000,
                s->tx_lead.frames,
                s->tx_lead.frames + wire_samples);

            if (wait)
            {
                pthread_mutex_unlock(&tx->ringbuf.lock);

                if (wait < 0)
                {
                    rig_debug(RIG_DEBUG_ERR, "K4 backend: TX sender lead exhausted at frame %llu\n",
                              (unsigned long long)s->tx_lead.frames);
                    begin_tx_recovery_locked(s);
                }

                return RIG_OK;
            }

            if (!socket_writable(s) || backlog_full)
            {
                pthread_mutex_unlock(&tx->ringbuf.lock);
                return RIG_OK;
            }

            s->audio_lead_deadline_ms = stream_tx_lead_deadline(&s->tx_lead, 12000,
                s->tx_lead.frames);
        }

        stream_ringbuf_consume_locked(&tx->ringbuf, pcm.raw, count);

        if (is_opus && count < max_bytes)
        {
            memset(pcm.raw + count, 0, max_bytes - count);
        }

        pthread_mutex_unlock(&tx->ringbuf.lock);

        if (!s->next_audio) { s->next_audio = s->tx_started_ms = now; }

        int64_t late = now - s->next_audio;
        unsigned char seq = s->sequence++;
        s->tx_lead.frames += wire_samples;
        int64_t deadline = k4_tx_advance_clock(&s->next_audio, s->tx_started_ms,
                                               s->tx_lead.frames);
        int congested = s->audio_wire_size || !socket_writable(s)
                        || backlog_full;

        if (!s->tx_lead.lead_ms && (now >= deadline || congested))
        {
            tx_drop_locked(s, samples, s->tx_retired_samples);
            s->tx_retired_samples += samples;

            if (!s->tx_stalled_since) { s->tx_stalled_since = now - late; }

            int64_t stalled = now - s->tx_stalled_since;

            if (stalled >= s->config->tx_stall_ms)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "K4 backend TX aborted: lateness_ms=%lld stall_ms=%lld budget_ms=%d; requesting RX\n",
                          (long long)late, (long long)stalled, s->config->tx_stall_ms);
                begin_tx_recovery_locked(s);
                return RIG_OK;
            }

            if (s->next_audio > now) { break; }

            continue;
        }

        s->audio_start_index = s->tx_retired_samples;
        s->tx_retired_samples += samples;
        unsigned char *wire = s->audio_wire;
        size_t payload = 0;
        wire[8] = 1; wire[9] = 1; wire[10] = seq;
        wire[11] = (unsigned char)s->config->encode_mode;
        wire[12] = (unsigned char)wire_samples;
        wire[13] = (unsigned char)(wire_samples >> 8);
        wire[14] = 0;

        if (is_opus)
        {
#ifdef HAVE_K4_OPUS
            unsigned char encoded[1500];
            int encoded_len = s->config->encode_mode == 2
                              ? opus_encode(s->tx_opus, pcm.s16, K4_TX_SAMPLES,
                                            encoded, sizeof(encoded))
                              : opus_encode_float(s->tx_opus, pcm.f32, K4_TX_SAMPLES,
                                                  encoded, sizeof(encoded));

            if (encoded_len <= 0 || 7 + (size_t)encoded_len + 12 > sizeof(s->audio_wire))
            { return -RIG_EIO; }

            memcpy(wire + 15, encoded, (size_t)encoded_len);
            payload = 7 + (size_t)encoded_len;
#else
            return -RIG_ENAVAIL;
#endif
        }
        else if (s->config->encode_mode == 0)
        {
            for (size_t i = 0; i < (size_t)samples * 2; ++i)
            {
                float x = pcm.f32[i];

                if (!isfinite(x)) { x = 0.0f; }

                if (x > 1.0f) { x = 1.0f; }
                else if (x < -1.0f) { x = -1.0f; }

                double scaled = (double)x * 8388607.0;
                int32_t v = (int32_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);

                if (v > 8388607) { v = 8388607; }
                else if (v < -8388608) { v = -8388608; }

                uint32_t u = (uint32_t)v;
                wire[15 + i * 4]     = (unsigned char)u;
                wire[15 + i * 4 + 1] = (unsigned char)(u >> 8);
                wire[15 + i * 4 + 2] = (unsigned char)(u >> 16);
                wire[15 + i * 4 + 3] = (unsigned char)(u >> 24);
            }

            payload = count + 7;
        }
        else
        {
            for (size_t i = 0; i < count / 2; ++i)
            { wire[15 + i * 2] = (unsigned char)pcm.s16[i]; wire[16 + i * 2] = (uint16_t)pcm.s16[i] >> 8; }

            payload = count + 7;
        }

        memcpy(wire, "\xfe\xfd\xfc\xfb", 4);
        wire[4] = wire[5] = 0;
        wire[6] = (unsigned char)(payload >> 8); wire[7] = (unsigned char)payload;
        memcpy(wire + 8 + payload, "\xfb\xfc\xfd\xfe", 4);
        s->audio_wire_size = payload + 12;
        s->audio_wire_offset = 0;
        s->audio_pcm_samples = samples;
        s->audio_write_started = now;
        s->audio_write_attempted = 0;
        s->audio_attempt_ms = 0;
        rc = audio_write_locked(s);

        if (rc == RIG_OK && !s->audio_wire_size) { s->tx_stalled_since = 0; }
        else if (rc == RIG_OK && !s->tx_stalled_since) { s->tx_stalled_since = now; }

        if (!s->tx_lead.lead_ms || rc != RIG_OK || s->audio_wire_size
                || !s->authority) { return rc; }

        rc = socket_queued(s, &queued);

        if (rc != RIG_OK) { return rc; }
    }

    return RIG_OK;
}

static int recover_tx_locked(struct k4_session *s)
{
    if (!s->tx_recovery) { return RIG_OK; }

    if (s->tx_recovery == K4_RECOVERY_BLOCKED) { return RIG_OK; }

    if (s->tx_recovery != K4_RECOVERY_RX && now_ms() >= s->recovery_deadline)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX recovery unconfirmed: stall_ms=%lld; CAT and RX retained, explicit RX required\n",
                  (long long)(now_ms() - s->recovery_deadline + K4_TIMEOUT_MS));
        s->tx_recovery = K4_RECOVERY_BLOCKED;
        pthread_cond_broadcast(&s->changed);
        return RIG_OK;
    }

    int rc = RIG_OK;

    if (s->tx_recovery == K4_RECOVERY_RX)
    {
        rc = send_cat(s, "RX");

        if (rc == RIG_OK)
        { s->tx_recovery = K4_RECOVERY_QUIET; s->recovery_deadline = now_ms() + K4_TIMEOUT_MS; }
    }
    else if (s->tx_recovery == K4_RECOVERY_QUIET && !s->pending
             && !s->pong_deadline && now_ms() >= s->recovery_next_query)
    {
        rc = send_ping_locked(s);

        if (rc == RIG_OK) { s->tx_recovery = K4_RECOVERY_PONG; }
    }
    else if (s->tx_recovery == K4_RECOVERY_PONG && !s->pong_deadline)
    {
        rc = send_cat(s, "TQX");

        if (rc == RIG_OK) { s->tx_recovery = K4_RECOVERY_TQ; }
    }

    return rc;
}

static void graceful_tcp_shutdown(struct k4_session *s)
{
    k4_shutdown_write(s->fd);
    int64_t deadline = now_ms() + 50;
    unsigned char discard[4096];

    for (;;)
    {
        int n = k4_recv(s->fd, discard, sizeof(discard));

        if (n == 0) { break; }

        if (n < 0)
        {
            if (!k4_sock_wouldblock(k4_sock_errno())) { break; }

            int64_t left = deadline - now_ms();

            if (left <= 0) { break; }

            k4_pollfd_t p = {s->fd, POLLIN, 0};

            if (k4_poll(&p, 1, (int)left) <= 0) { break; }
        }
    }
}

static void *worker(void *opaque)
{
    struct k4_session *s = opaque;

    for (;;)
    {
        pthread_mutex_lock(&s->lock);

        if (s->stop || s->error)
        {
            if (s->need_rx && !s->audio_wire_size)
            {
                int off_result = send_cat(s, "RX");
                rig_debug(RIG_DEBUG_ERR,
                          "K4 backend session shutdown RX submission: result=%d; radio state unconfirmed receive_stall_ms=%lld\n",
                          off_result, (long long)(now_ms() - s->last_receive));
                s->need_rx = 0;
            }

            int clean_close = s->stop && !s->audio_wire_size
                              && (!s->error || s->error == -RIG_ENAVAIL);

            if (s->ssl && clean_close)
            {
                (void)tls_io(s, K4_TLS_SHUTDOWN, NULL, 0);
            }

            if (!s->udp && clean_close)
            {
                graceful_tcp_shutdown(s);
            }
            else
            {
                k4_shutdown_socket(s->fd);
            }

            pthread_mutex_unlock(&s->lock);
            break;
        }

        int rc = receive_locked(s, NULL);

        if (rc == RIG_OK && s->error) { rc = s->error; }

        if (rc == RIG_OK && s->pong_deadline && now_ms() >= s->pong_deadline)
        { rc = -RIG_ETIMEOUT; }

        if (rc == RIG_OK && s->rx_encoding_deadline
                && now_ms() >= s->rx_encoding_deadline)
        { rc = -RIG_EPROTO; }

        if (rc == RIG_OK) { rc = audio_write_locked(s); }

        int queued = 0;

        if (rc == RIG_OK && s->tx_queue_available) { rc = socket_queued(s, &queued); }

        int control_ready = !s->audio_wire_size
                            && queued < s->config->tx_backlog_ms * (int)(tx_bytes_per_ms(s) / 2)
                            && (s->config->encode_mode < 2
                                || opus_backlog_ms(s, queued) * 2 < s->config->tx_backlog_ms)
                            && socket_writable(s);

        if (rc == RIG_OK && control_ready) { rc = recover_tx_locked(s); }

        if (rc == RIG_OK && s->pending && now_ms() >= s->command_deadline) { expire_command_locked(s); }

        if (rc == RIG_OK && control_ready && !s->tx_recovery && s->need_rx
                && s->tx_generation != s->generation)
        {
            rc = send_cat(s, "RX");
            rig_debug(rc == RIG_OK ? RIG_DEBUG_VERBOSE : RIG_DEBUG_ERR,
                      "K4 backend TX cancellation RX submission: result=%d; radio state unconfirmed receive_stall_ms=%lld\n",
                      rc, (long long)(now_ms() - s->last_receive));

            if (rc == RIG_OK) { s->need_rx = 0; }

            if (s->pending && !strcmp(s->command, "TX"))
            {
                s->pending = 0;
                s->result = -RIG_ENAVAIL;
                pthread_cond_broadcast(&s->changed);
            }
        }

        if (rc == RIG_OK && control_ready && s->pending && !s->sent && s->barrier == 1
                && !s->pong_deadline)
        {
            rc = send_ping_locked(s);

            if (rc == RIG_OK) { s->barrier = 2; }
        }

        if (rc == RIG_OK && control_ready && s->pending && !s->sent && (s->barrier == 0
                || s->barrier == 3))
        {
            rc = send_cat(s, s->command);
            s->sent = 1;

            if (rc == RIG_OK && !s->expected[0])
            {
                s->pending = 0;
                s->result = RIG_OK;
                pthread_cond_broadcast(&s->changed);
            }
        }

        if (rc == RIG_OK && control_ready && s->pending && s->sent
                && s->retained == 2 && !s->pong_deadline)
        {
            rc = send_ping_locked(s);

            if (rc == RIG_OK) { s->retained = 3; }
        }

        if (rc == RIG_OK && control_ready && !s->tx_recovery && !s->pending
                && !s->pong_deadline
                && now_ms() - s->last_ping >= 1000)
        {
            rc = send_ping_locked(s);
        }

        if (rc == RIG_OK && s->rx && now_ms() - s->rx_last_anchor >= 1000) { rx_anchor_locked(s, 0); }

        if (rc == RIG_OK) { rc = tx_locked(s); }

        int more = 0;

        if (rc == RIG_OK) { rc = receive_locked(s, &more); }

        if (rc == RIG_OK && now_ms() - s->last_receive > K4_LIVENESS_MS)
        { rc = -RIG_ETIMEOUT; }

        if (rc != RIG_OK) { fail_locked(s, rc); }

        int poll_skip = !s->stop && !s->error
                        && (more || (s->ssl && SSL_pending(s->ssl) > 0));
        pthread_mutex_unlock(&s->lock);

        if (!poll_skip)
        {
            k4_pollfd_t p = {s->fd, POLLIN, 0};
            k4_poll(&p, 1, 2);
        }
    }

    return NULL;
}

static int wait_recovery_locked(struct k4_session *s)
{
    while (s->tx_recovery && !s->error && !s->stop)
        if (wait_changed_until(s, s->recovery_deadline) == ETIMEDOUT && s->tx_recovery)
        { return -RIG_ETIMEOUT; }

    return s->error ? s->error : s->stop ? -RIG_ENAVAIL : RIG_OK;
}

/* Client queries fail the session on a reply timeout to preserve correlation. */
static int transaction_locked(struct k4_session *s, const char *command,
                              char *reply, size_t size, int fresh, int recovery_rx,
                              enum k4_readback readback, int64_t deadline)
{
    char key[4];

    if (!command || strlen(command) < 2 || strlen(command) >= K4_CAT_MAX
            || (size && !reply)) { return -RIG_EINVAL; }

    if (size && rig_get_cache_timeout_ms(s->rig, HAMLIB_CACHE_ALL) == 0) { fresh = 1; }

    int verified_setter = 0;
    /* TX authority belongs exclusively to set_ptt. */
    int validation = recovery_rx && !strcmp(command, "RX") ? RIG_OK
                     : validate_cat(command, s->udp, &verified_setter);

    if (validation != RIG_OK) { return validation; }

    key_of(command, key);
    pthread_mutex_lock(&s->lock);
    int rc = s->error ? s->error : !s->started || s->stop ? -RIG_ENAVAIL : RIG_OK;

    if (rc == RIG_OK && s->tx_recovery && s->tx_recovery != K4_RECOVERY_BLOCKED)
    { rc = wait_recovery_locked(s); }

    if (rc == RIG_OK && !s->udp && size && !fresh && cached_query(command))
    {
        for (size_t i = 0; i < s->cache_count; ++i)
            if (!strcmp(s->cache[i].key, key))
            {
                if (strlen(s->cache[i].value) >= size) { rc = -RIG_EPROTO; }
                else { strcpy(reply, s->cache[i].value); }

                pthread_mutex_unlock(&s->lock);
                return rc;
            }
    }

    int64_t timeout = K4_TIMEOUT_MS;
    if (rc == RIG_OK && deadline > 0)
    {
        int64_t remaining = deadline - rig_monotonic_ms();

        /* A setter's poll window limits admission. Cutting a retained query
         * short between its PONG fences would lose CAT reply correlation. */
        if (remaining <= 0) { rc = -RIG_ETIMEOUT; }
        else if (readback != K4_RETAINED_REPLY) { timeout = remaining; }
    }

    if (rc == RIG_OK)
    {
        s->command_deadline = now_ms() + timeout;
        if (verified_setter && !size)
        {
            s->observing_setter = 1;
            s->setter_error = 0;
            key_of(command, s->setter_expected);
        }

        int retained = readback == K4_RETAINED_REPLY;
        s->awaiting_udp_em = readback == K4_UDP_STARTUP_EM;
        s->response[0] = 0;
        s->retained = retained && !s->udp;
        s->retained_error = retained && s->observing_setter
                            && !strcmp(key, s->setter_expected) && s->setter_error;

        if (retained) { s->observing_setter = s->setter_error = 0; }

        strcpy(s->command, command);
        strcpy(s->expected, size ? key : "");

        if (!size)
        {
            /* Compound setters and mode changes can change several CAT fields. */
            s->cache_count = 0;
        }

        for (const char *part = command; *part;)
        {
            size_t length = strcspn(part, ";");

            if (length > 2 && (!strncmp(part, "SB", 2) || !strncmp(part, "MX", 2)
                               || !strncmp(part, "FX", 2)
                               || (length == 3 && !strncmp(part, "DV1", 3))))
            {
                struct k4_session *audio = audio_session(s);

                if (audio != s) { pthread_mutex_lock(&audio->lock); }

                if (audio->rx)
                {
                    audio->rx_route_valid = 0;
                    stream_mark_failed(audio->rx, RIG_COMM_REASON_NONE);
                }

                if (audio != s) { pthread_mutex_unlock(&audio->lock); }

                break;
            }

            part += length;

            if (*part) { ++part; }
        }

        s->pending = 1;
        s->sent = 0;
        /* PONG fences CAT reports only on an ordered transport. */
        s->barrier = size && !s->udp;

        while (s->pending && !s->error)
        {
            if (wait_changed_until(s, s->command_deadline) == ETIMEDOUT && s->pending)
            {
                expire_command_locked(s);
                break;
            }
        }

        rc = s->result;
        s->awaiting_udp_em = 0;

        if (rc == RIG_OK && retained && s->retained_error) { rc = -RIG_ERJCTED; }

        if (rc == RIG_OK && size)
        {
            if (strlen(s->response) >= size) { rc = -RIG_EPROTO; }
            else { strcpy(reply, s->response); }
        }
    }

    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int transaction(struct k4_session *s, const char *command, char *reply,
                       size_t size, int fresh, int recovery_rx, enum k4_readback readback,
                       int64_t deadline)
{
    if (!s) { return -RIG_EINVAL; }

    pthread_mutex_lock(&s->transaction);
    int rc = transaction_locked(s, command, reply, size, fresh, recovery_rx,
                                readback, deadline);
    pthread_mutex_unlock(&s->transaction);
    return rc;
}

int k4_network_transaction(RIG *rig, const char *command, char *reply,
                           size_t size)
{
    return transaction(session(rig), command, reply, size, 0, 0, 0, 0);
}

int k4_network_query_fresh(RIG *rig, const char *command, char *reply,
                           size_t size)
{
    if (!size || !reply) { return -RIG_EINVAL; }

    return transaction(session(rig), command, reply, size, 1, 0, 0, 0);
}

int k4_network_query_retained(RIG *rig, const char *command, char *reply,
                              size_t size)
{
    return k4_network_query_retained_until(rig, command, reply, size, 0);
}

int k4_network_query_retained_until(RIG *rig, const char *command, char *reply,
                                    size_t size, int64_t deadline)
{
    if (!size || !reply) { return -RIG_EINVAL; }

    return transaction(session(rig), command, reply, size, 1, 0,
                       K4_RETAINED_REPLY, deadline);
}

static int open_error(struct k4_session *s, const char *reason, int rc,
                      int detail)
{
    rig_debug(RIG_DEBUG_ERR,
              "K4 backend session open failed: %s (result=%d detail=%d stall_ms=%lld)\n",
              reason, rc, detail, (long long)(now_ms() - s->opening_started));
    return rc;
}

static int handshake_error(struct k4_session *s, int result, int error,
                           int saved_errno)
{
    char reasons[2048] = "";
    size_t used = 0;
    unsigned long code;

    /* Snapshot the queue before a caller's debug callback can use OpenSSL.
     * Error-code strings exclude supplemental data that might contain secrets. */
    while ((code = ERR_get_error()) != 0)
    {
        char reason[256];
        ERR_error_string_n(code, reason, sizeof(reason));
        int n = snprintf(reasons + used, sizeof(reasons) - used,
                         "%s%s", used ? "; " : "", reason);

        if (n > 0)
        {
            size_t available = sizeof(reasons) - used;
            used += (size_t)n < available ? (size_t)n : available - 1;
        }
    }

    if (error == SSL_ERROR_SYSCALL && saved_errno)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend session open failed: TLS PSK handshake: socket error %d (%s); %s "
                  "(result=%d ssl_error=%d ssl_return=%d stall_ms=%lld)\n",
                  saved_errno, strerror(saved_errno),
                  used ? reasons : "no OpenSSL reason supplied",
                  -RIG_EPROTO, error, result, (long long)(now_ms() - s->opening_started));
    }
    else
    {
        const char *fallback = error == SSL_ERROR_ZERO_RETURN
                               ? "peer closed TLS during handshake"
                               : error == SSL_ERROR_SYSCALL && result == 0
                               ? "unexpected EOF from peer during handshake"
                               : "no OpenSSL reason supplied";
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend session open failed: TLS PSK handshake: %s "
                  "(result=%d ssl_error=%d ssl_return=%d stall_ms=%lld)\n",
                  used ? reasons : fallback, -RIG_EPROTO, error, result,
                  (long long)(now_ms() - s->opening_started));
    }

    return -RIG_EPROTO;
}

static int read_password(struct k4_session *s)
{
    if (s->config->net_password[0] && s->config->password_file[0])
    {
        return open_error(s, "net_password and k4_password_file cannot both be set",
                          -RIG_ECONF, 0);
    }

    if (s->config->net_password[0])
    {
        size_t len = strlen(s->config->net_password);

        if (len >= sizeof(s->password) || strchr(s->config->net_password, '\r')
                || strchr(s->config->net_password, '\n'))
        {
            return open_error(s, "net_password exceeds maximum length or contains newlines",
                              -RIG_ECONF, 0);
        }

        memcpy(s->password, s->config->net_password, len);
        s->password_len = len;
        return RIG_OK;
    }

    if (!s->config->password_file[0]) { return open_error(s, "k4_password_file or net_password is not configured", -RIG_ECONF, 0); }

#ifdef _WIN32
    FILE *fp = fopen(s->config->password_file, "rb");

    if (!fp) { return open_error(s, "password file open failed; detail is errno", -RIG_ECONF, errno); }

    int rc = -RIG_ECONF;
    const char *reason = "password file must contain one nonempty line";
    size_t n = fread(s->password, 1, sizeof(s->password), fp);
    int extra = fgetc(fp);
    fclose(fp);

    if (extra != EOF || n == 0 || n >= sizeof(s->password))
    {
        reason = n == 0 ? "password file must contain one nonempty line"
                 : "password file size is outside the supported range";
    }
    else
    {
        if (n && s->password[n - 1] == '\n') { --n; }

        if (n && s->password[n - 1] == '\r') { --n; }

        if (n > 0 && !memchr(s->password, '\n', n) && !memchr(s->password, 0, n))
        {
            s->password_len = n;
            rc = RIG_OK;
        }
    }

    return rc == RIG_OK ? rc : open_error(s, reason, rc, 0);
#else
    struct stat st;

    int fd = open(s->config->password_file, O_RDONLY | O_NOFOLLOW);

    if (fd < 0) { return open_error(s, "password file open failed; detail is errno", -RIG_ECONF, errno); }

    int rc = -RIG_ECONF;
    const char *reason = "password file must contain one nonempty line";
    int detail = 0;

    if (fstat(fd, &st) != 0) { reason = "password file stat failed; detail is errno"; detail = errno; }
    else if (!S_ISREG(st.st_mode)) { reason = "password file must be a regular file"; }
    else if (st.st_uid != geteuid()) { reason = "password file must belong to the current user"; }
    else if ((st.st_mode & 0777) != 0600) { reason = "password file permissions must be 0600"; }
    else if (st.st_size <= 0 || st.st_size >= (off_t)sizeof(s->password))
    { reason = "password file size is outside the supported range"; }
    else
    {
        ssize_t n = read(fd, s->password, sizeof(s->password));

        if (n == st.st_size)
        {
            if (n && s->password[n - 1] == '\n') { --n; }

            if (n && s->password[n - 1] == '\r') { --n; }

            if (n > 0 && !memchr(s->password, '\n', n) && !memchr(s->password, 0, n))
            {
                s->password_len = (size_t)n;
                rc = RIG_OK;
            }
        }
        else { reason = "password file read failed or was incomplete; detail is errno"; detail = n < 0 ? errno : 0; }
    }

    close(fd);
    return rc == RIG_OK ? rc : open_error(s, reason, rc, detail);
#endif
}

static unsigned int psk(SSL *ssl, const char *hint, char *identity,
                        unsigned int identity_max, unsigned char *key,
                        unsigned int key_max)
{
    struct k4_session *s = SSL_get_app_data(ssl);
    (void)hint;

    if (!identity_max || s->password_len > key_max) { return 0; }

    identity[0] = 0;
    memcpy(key, s->password, s->password_len);
    return (unsigned int)s->password_len;
}

static int connect_session(struct k4_session *s, const char *endpoint)
{
    if (s->udp && !s->config->tls)
    { return open_error(s, "UDP transport requires DTLS (k4_tls=1)", -RIG_ECONF, 0); }

    char host[256];
    unsigned port = s->config->tls ? 9204 : 9205;
    struct sockaddr_storage address;
    socklen_t address_len;
    const char *colon = strrchr(endpoint, ':');
    size_t length = strlen(endpoint);

    if (colon)
    {
        char *end;
        unsigned long value = strtoul(colon + 1, &end, 10);

        if (!value || value > 65535 || *end)
        { return open_error(s, "endpoint port must be in 1..65535", -RIG_ECONF, 0); }

        port = (unsigned)value;
        length = (size_t)(colon - endpoint);
    }

    if (!length || length >= sizeof(host))
    { return open_error(s, "endpoint host is missing or too long", -RIG_ECONF, 0); }

    memcpy(host, endpoint, length);
    host[length] = 0;
    memset(&address, 0, sizeof(address));
    struct sockaddr_in *v4 = (struct sockaddr_in *)&address;

    if (inet_pton(AF_INET, host, &v4->sin_addr) == 1)
    {
        v4->sin_family = AF_INET;
        v4->sin_port = htons((uint16_t)port);
        address_len = sizeof(*v4);
    }
    /* Numeric IPv4 keeps connection deadlines bounded. */
    else { return open_error(s, "endpoint requires a numeric IPv4 address", -RIG_ECONF, 0); }

    s->fd = socket(AF_INET, s->udp ? SOCK_DGRAM : SOCK_STREAM, 0);

    if (s->fd == K4_INVALID_SOCKET) { return open_error(s, "socket creation failed; detail is errno", -RIG_EIO, k4_sock_errno()); }

    int send_buffer = s->config->tx_backlog_ms * (int)tx_bytes_per_ms(s) * 4;

    if (s->udp)
    {
        if (send_buffer < 65536) { send_buffer = 65536; }

        int recv_buffer = 262144;

        if (setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, (const char *)&send_buffer,
                       sizeof(send_buffer)))
        { return open_error(s, "UDP send-buffer setup failed; detail is errno", -RIG_EIO, k4_sock_errno()); }

        setsockopt(s->fd, SOL_SOCKET, SO_RCVBUF, (const char *)&recv_buffer,
                   sizeof(recv_buffer));
    }
    else
    {
        int nodelay = 1;
        /* Kernel accounting includes per-packet memory beyond wire bytes; the
         * output-queue check, rather than this allocation, bounds audio latency. */

        if (setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay,
                       sizeof(nodelay))
                || setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, (const char *)&send_buffer,
                              sizeof(send_buffer)))
        { return open_error(s, "TCP latency/buffer setup failed; detail is errno", -RIG_EIO, k4_sock_errno()); }

    }

#ifdef SO_NOSIGPIPE
    {
        int yes = 1;

        if (setsockopt(s->fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&yes,
                       sizeof(yes)))
        { return open_error(s, "socket SIGPIPE suppression failed", -RIG_EIO, k4_sock_errno()); }
    }
#endif

    if (k4_set_nonblock(s->fd) != 0)
    { return open_error(s, "nonblocking socket setup failed; detail is errno", -RIG_EIO, k4_sock_errno()); }

    int rc = connect(s->fd, (struct sockaddr *)&address, address_len);
    int64_t deadline = now_ms() + K4_TIMEOUT_MS;

    if (rc < 0)
    {
        int err = k4_sock_errno();

        if (s->udp || !k4_sock_inprogress(err))
        { return open_error(s, s->udp ? "UDP connect failed; detail is errno" : "TCP connect failed; detail is errno", -RIG_EIO, err); }

        rc = socket_wait(s->fd, POLLOUT, deadline);

        if (rc != RIG_OK) { return open_error(s, "TCP connection wait failed", rc, 0); }

        int error = 0;
        socklen_t len = sizeof(error);

        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, (char *)&error, &len))
        { return open_error(s, "TCP connection status failed; detail is errno", -RIG_EIO, k4_sock_errno()); }

        if (error) { return open_error(s, "TCP connect failed; detail is errno", -RIG_EIO, error); }
    }

    /* Some kernels retune send capacity during connect. */
    if (setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, (const char *)&send_buffer,
                   sizeof(send_buffer)))
    { return open_error(s, "connected socket send-buffer setup failed", -RIG_EIO, k4_sock_errno()); }

#ifdef _WIN32
    s->tcp_retransmitted = 0;
#endif
    int queued;
    rc = socket_queued(s, &queued);
    s->tx_queue_available = !s->udp && rc == RIG_OK;

    if (rc != RIG_OK && rc != -RIG_ENAVAIL)
    { return open_error(s, "socket output-queue query failed", rc, 0); }

    if (!s->udp && !s->tx_queue_available)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "K4 backend: TCP audio TX unavailable without output-queue accounting\n");
    }

    if (s->config->tls)
    {
        int proto = s->udp ? DTLS1_2_VERSION : TLS1_2_VERSION;
        s->ssl_ctx = SSL_CTX_new(s->udp ? DTLS_client_method() : TLS_client_method());

        if (!s->ssl_ctx) { return open_error(s, "TLS context creation failed", -RIG_EIO, 0); }

        if (!SSL_CTX_set_min_proto_version(s->ssl_ctx, proto)
                || !SSL_CTX_set_max_proto_version(s->ssl_ctx, proto)
                || !SSL_CTX_set_cipher_list(s->ssl_ctx, K4_PSK_CIPHERS))
        { return open_error(s, "TLS protocol or PSK cipher setup failed", -RIG_EIO, 0); }

        SSL_CTX_set_psk_client_callback(s->ssl_ctx, psk);
        s->ssl = SSL_new(s->ssl_ctx);

        if (!s->ssl) { return open_error(s, "TLS session creation failed", -RIG_EIO, 0); }

        SSL_set_app_data(s->ssl, s);

        if (s->udp)
        {
            BIO *bio = BIO_new_dgram((int)s->fd, BIO_NOCLOSE);

            if (!bio) { return open_error(s, "DTLS datagram BIO creation failed", -RIG_EIO, 0); }

            BIO_ctrl_set_connected(bio, &address);
            SSL_set_bio(s->ssl, bio, bio);
            SSL_set_options(s->ssl, SSL_OP_NO_QUERY_MTU);
            SSL_set_mtu(s->ssl, 1200);
        }
        else
        {
            SSL_set_fd(s->ssl, (int)s->fd);
        }

        for (;;)
        {
            ERR_clear_error();
            errno = 0;
            rc = tls_io(s, K4_TLS_CONNECT, NULL, 0);
            int saved_errno = k4_sock_errno();

            if (rc == 1) { break; }

            int error = SSL_get_error(s->ssl, rc);

            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
            { return handshake_error(s, rc, error, saved_errno); }

            int64_t wait_deadline = deadline;

            if (s->udp)
            {
                struct timeval tv;

                if (DTLSv1_get_timeout(s->ssl, &tv) == 1)
                {
                    int64_t dtls_deadline = now_ms() + (int64_t)tv.tv_sec * 1000
                                            + tv.tv_usec / 1000;

                    if (dtls_deadline < wait_deadline) { wait_deadline = dtls_deadline; }
                }
            }

            rc = socket_wait(s->fd, error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT,
                             wait_deadline);

            if (s->udp && rc == -RIG_ETIMEOUT && now_ms() < deadline)
            {
                DTLSv1_handle_timeout(s->ssl);
                continue;
            }

            if (rc != RIG_OK) { return open_error(s, "TLS handshake wait failed", rc, 0); }

            if (s->udp) { DTLSv1_handle_timeout(s->ssl); }
        }
    }
    else
    {
        unsigned char digest[SHA384_DIGEST_LENGTH], hex[SHA384_DIGEST_LENGTH * 2];
        static const char digits[] = "0123456789abcdef";
        SHA384(s->password, s->password_len, digest);

        for (size_t i = 0; i < sizeof(digest); ++i)
        {
            hex[i * 2] = digits[digest[i] >> 4];
            hex[i * 2 + 1] = digits[digest[i] & 15];
        }

        rc = send_bytes(s, hex, sizeof(hex));
        OPENSSL_cleanse(hex, sizeof(hex));
        OPENSSL_cleanse(digest, sizeof(digest));

        if (rc != RIG_OK) { return open_error(s, "plaintext authentication submission failed", rc, 0); }
    }

    return RIG_OK;
}

static void close_session(struct k4_session *s)
{
    pthread_mutex_lock(&s->lock);
    ++s->generation;
    s->authority = 0;
    s->stop = 1;
    fail_locked(s, -RIG_ENAVAIL);
    pthread_mutex_unlock(&s->lock);

    int had_worker = s->started;

    if (s->started) { pthread_join(s->thread, NULL); s->started = 0; }

#ifdef HAVE_K4_OPUS

    if (s->rx_opus) { opus_decoder_destroy(s->rx_opus); s->rx_opus = NULL; }

    if (s->tx_opus) { opus_encoder_destroy(s->tx_opus); s->tx_opus = NULL; }

#endif

    if (!had_worker && s->udp && s->ssl) { (void)tls_io(s, K4_TLS_SHUTDOWN, NULL, 0); }

    if (s->ssl) { SSL_free(s->ssl); s->ssl = NULL; }

    if (s->ssl_ctx) { SSL_CTX_free(s->ssl_ctx); s->ssl_ctx = NULL; }

    if (s->fd != K4_INVALID_SOCKET) { k4_close_socket(s->fd); s->fd = K4_INVALID_SOCKET; }

    OPENSSL_cleanse(s->password, sizeof(s->password));
    s->password_len = 0;
}

static int verify_audio_format(struct k4_session *s, const char *setting)
{
    char reply[16];

    if (!s->udp)
    {
        int rc = transaction(s, "EM", reply, sizeof(reply), 1, 0,
                             K4_RETAINED_REPLY, 0);
        return rc == RIG_OK && strcmp(reply, setting) ? -RIG_EPROTO : rc;
    }

    const int64_t deadline = rig_monotonic_ms() + K4_TIMEOUT_MS;
    int confirmed_once = 0;

    for (;;)
    {
        int64_t probe = rig_monotonic_ms() + (K4_TIMEOUT_MS + 2) / 3;

        if (probe > deadline) { probe = deadline; }

        int rc = transaction(s, "EM", reply, sizeof(reply), 1, 0,
                             K4_UDP_STARTUP_EM, probe);

        /* UDP cannot fence the RDY dump. An isolated matching report needs
         * corroboration from a second explicit query before publication. */
        if (rc == RIG_OK)
        {
            if (confirmed_once) { return RIG_OK; }
            confirmed_once = 1;
            continue;
        }

        if ((rc != -RIG_ETIMEOUT && rc != -RIG_EPROTO) || probe == deadline
                || rig_monotonic_ms() >= deadline)
        {
            return rc;
        }

        confirmed_once = 0;
        rc = transaction(s, setting, NULL, 0, 0, 0, K4_FIRST_REPLY, deadline);
        if (rc != RIG_OK) { return rc; }
    }
}

static int open_session(struct k4_session *s, char *serial)
{
    RIG *rig = s->rig;
    int control = s == session(rig);
    s->opening_started = now_ms();

    if (s->started || s->rx || s->tx)
    { return open_error(s, "session or stream is already active", -RIG_ECONF, 0); }

    s->stop = s->error = s->authority = 0;
    s->need_rx = 0;
    s->tx_confirmation = K4_TX_UNCONFIRMED;
    s->input_len = s->cat_len = s->cache_count = 0;
    s->cat_overflow = 0;
    s->pong_deadline = s->barrier = 0;
    s->rx_encoding_deadline = 0;
    s->rx_sequence_valid = 0;
    s->tx_recovery = K4_RECOVERY_NONE;
    s->observing_setter = s->setter_error = s->retained = 0;
    s->audio_wire_size = s->audio_wire_offset = 0;
    s->plain_bytes_sent = 0;
    s->opus_backlog.count = 0;
    int rc = read_password(s);

    if (rc == RIG_OK) { rc = connect_session(s, RIGPORT(rig)->pathname); }

    OPENSSL_cleanse(s->password, sizeof(s->password));
    s->password_len = 0;

    if (rc != RIG_OK) { return rc; }

    s->last_receive = s->last_ping = now_ms();
    s->started = 1;
    int thread_error = pthread_create(&s->thread, NULL, worker, s);

    if (thread_error)
    {
        s->started = 0;
        return open_error(s, "session worker creation failed; detail is pthread error",
                          -RIG_EIO, thread_error);
    }

    char identity[32];
    const char *stage = "K4 identity query after authentication failed";
    rc = transaction(s, "K4", identity, sizeof(identity), 0, 0, 0, 0);

    if (rc == RIG_OK && strcmp(identity, "K40") && strcmp(identity, "K41")) { rc = -RIG_EPROTO; }

    if (rc == RIG_OK && serial)
    {
        stage = "expected serial validation failed";
        rc = transaction(s, "SN", identity, sizeof(identity), 1, 0, 0, 0);

        if (rc == RIG_OK)
        {
            if (strncmp(identity, "SN", 2) || strlen(identity + 2) != 5
                    || strspn(identity + 2, "0123456789") != 5) { rc = -RIG_EPROTO; }
            else if (serial[0] && strcmp(identity + 2, serial)) { rc = -RIG_ECONF; }
            else { strcpy(serial, identity + 2); }
        }
    }

    if (rc == RIG_OK && control)
    {
        stage = "radio options query failed";
        rc = transaction(s, "OM", identity, sizeof(identity), 1, 0, 0, 0);

        if (rc == RIG_OK)
        {
            struct kenwood_priv_data *priv = STATE(rig)->priv;
            priv->is_k4hd = strchr(identity + 2, 'S') && strchr(identity + 2, 'H');
            priv->is_k4d = strchr(identity + 2, 'S') && !priv->is_k4hd;
            priv->is_k4 = !priv->is_k4hd && !priv->is_k4d;
            priv->has_kpa3 = strchr(identity + 2, 'P') != NULL;
        }
    }

    if (rc == RIG_OK) { stage = "RDY session setup failed"; rc = transaction(s, "RDY", NULL, 0, 0, 0, 0, 0); }

    if (rc == RIG_OK) { stage = "K40 compatibility setup failed"; rc = transaction(s, "K40", NULL, 0, 0, 0, 0, 0); }

    if (rc == RIG_OK) { stage = "K22 compatibility setup failed"; rc = transaction(s, "K22", NULL, 0, 0, 0, 0, 0); }

    if (s->separate_audio) { return rc == RIG_OK ? rc : open_error(s, stage, rc, 0); }

    char em_cmd[16];
    snprintf(em_cmd, sizeof(em_cmd), "EM%d", s->config->encode_mode);

    if (rc == RIG_OK) { stage = "EM audio format setup failed"; rc = transaction(s, em_cmd, NULL, 0, 0, 0, 0, 0); }

    if (rc == RIG_OK && s->config->latency >= 0)
    {
        char latency[16];
        snprintf(latency, sizeof(latency), "SL%d", s->config->latency);
        stage = "explicit streaming latency setup failed";
        rc = transaction(s, latency, NULL, 0, 0, 0, 0, 0);
    }

    if (rc == RIG_OK)
    {
        stage = "audio format verification failed";
        rc = verify_audio_format(s, em_cmd);
    }

    return rc == RIG_OK ? rc : open_error(s, stage, rc, 0);
}

static int set_stream_caps(struct k4_session *s)
{
    RIG *rig = s->rig;
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    priv->k2_ext_lvl = 2;
    priv->no_id = 1;
    rig_stream_format_t fmt = session_pcm_format(s);
    struct rig_stream_caps session_caps[3] = {0};
    session_caps[0].type = RIG_STREAM_TYPE_AUDIO_RX;
    session_caps[0].formats = fmt;
    session_caps[0].sample_rates[0] = 12000;
    session_caps[0].channels[0] = 1;
    session_caps[0].max_streams = 1;
    session_caps[1].type = RIG_STREAM_TYPE_AUDIO_TX;
    session_caps[1].formats = fmt;
    session_caps[1].sample_rates[0] = 12000;
    session_caps[1].channels[0] = session_tx_channels(s);
    session_caps[1].max_streams = 1;
    return stream_set_session_caps(rig, session_caps,
                                   s == session(rig) && s->tx_queue_available ? 2 : 1);
}

static void init_session(struct k4_session *s, RIG *rig,
                         struct k4_settings *config)
{
    s->rig = rig;
    s->config = config;
    s->fd = K4_INVALID_SOCKET;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->transaction, NULL);
    pthread_mutex_init(&s->ptt_lock, NULL);
#if !defined(_WIN32) && defined(_POSIX_CLOCK_SELECTION) && _POSIX_CLOCK_SELECTION >= 0
    pthread_condattr_t attr;

    if (pthread_condattr_init(&attr) == 0)
    {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0
                && pthread_cond_init(&s->changed, &attr) == 0) { s->changed_monotonic = 1; }

        pthread_condattr_destroy(&attr);
    }

#endif

    if (!s->changed_monotonic) { pthread_cond_init(&s->changed, NULL); }
}

static void destroy_session(struct k4_session *s)
{
    pthread_cond_destroy(&s->changed);
    pthread_mutex_destroy(&s->transaction);
    pthread_mutex_destroy(&s->ptt_lock);
    pthread_mutex_destroy(&s->lock);
}

static int k4_close(RIG *rig)
{
    struct k4_session *control = session(rig);

    if (control)
    {
        close_session(control);

        if (control->separate_audio)
        {
            close_session(control->separate_audio);
            destroy_session(control->separate_audio);
            free(control->separate_audio);
            control->separate_audio = NULL;
        }
    }

    return RIG_OK;
}

static int k4_open(RIG *rig)
{
    struct k4_session *control = session(rig);
    int audio_udp = control->config->audio_transport == K4_AUDIO_SAME
                    ? control->udp : control->config->audio_transport == K4_AUDIO_UDP;

    if ((control->udp || audio_udp) && !control->config->tls)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend: UDP transport requires DTLS (k4_tls=1)\n");
        return -RIG_ECONF;
    }

    if (control->started || control->separate_audio) { return -RIG_ECONF; }

    struct kenwood_priv_data *priv = STATE(rig)->priv;
    priv->split = RIG_SPLIT_OFF;

    if (audio_udp != control->udp)
    {
        control->separate_audio = calloc(1, sizeof(*control->separate_audio));

        if (!control->separate_audio) { return -RIG_ENOMEM; }

        init_session(control->separate_audio, rig, control->config);
        control->separate_audio->udp = audio_udp;
    }

    char serial[16];
    strcpy(serial, control->config->serial);
    int rc = open_session(control, control->separate_audio
                          || serial[0] ? serial : NULL);

    if (rc == RIG_OK && control->separate_audio) { rc = open_session(control->separate_audio, serial); }

    if (rc == RIG_OK)
    {
        struct k4_session *audio = audio_session(control);
        pthread_mutex_lock(&control->lock);

        if (audio != control) { pthread_mutex_lock(&audio->lock); }

        rc = control->error ? control->error : audio->error;

        if (rc == RIG_OK) { rc = set_stream_caps(audio); }

        if (rc == RIG_OK)
        {
            rig_comm_status_store(STATE(rig), RIG_COMM_STATUS_OK);
            STATE(rig)->comm_reason = RIG_COMM_REASON_NONE;
        }

        if (audio != control) { pthread_mutex_unlock(&audio->lock); }

        pthread_mutex_unlock(&control->lock);
    }

    if (rc != RIG_OK) { k4_close(rig); }

    return rc;
}

static int k4_init(RIG *rig)
{
    int rc = kenwood_init(rig);

    if (rc != RIG_OK) { return rc; }

    struct k4_backend *backend = calloc(1, sizeof(*backend));

    if (!backend) { kenwood_cleanup(rig); return -RIG_ENOMEM; }

#ifdef _WIN32
    WSADATA wsa;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        free(backend);
        kenwood_cleanup(rig);
        return -RIG_EIO;
    }

#endif
    ((struct kenwood_priv_data *)STATE(rig)->priv)->data = backend;
    struct k4_session *s = &backend->control;
    init_session(s, rig, &backend->config);
    s->config->tls = 1;
    s->config->encode_mode = 1;
    s->config->opus_bitrate = 24000;
    s->config->opus_tx_channels = 2;
    s->config->tx_backlog_ms = 200;
    s->config->tx_stall_ms = 1500;
    s->config->record_ms = 5000;
    s->config->rx_buffer_ms = 3000;
    s->config->ptt_wait_ms = 2000;
    s->config->latency = -1;
    return RIG_OK;
}

static int k4_cleanup(RIG *rig)
{
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    struct k4_backend *backend = priv ? priv->data : NULL;

    if (backend)
    {
        k4_close(rig);
        OPENSSL_cleanse(backend->config.net_password,
                        sizeof(backend->config.net_password));
        destroy_session(&backend->control);
#ifdef _WIN32
        WSACleanup();
#endif
        free(backend);
        priv->data = NULL;
    }

    return kenwood_cleanup(rig);
}

static int k4_set_conf(RIG *rig, hamlib_token_t token, const char *value)
{
    struct k4_session *s = session(rig);

    if (token == K4_TX_LEAD)
    {
        if (strcmp(value, "0") && strcmp(value, "100") && strcmp(value, "200"))
        { return -RIG_EINVAL; }

        pthread_mutex_lock(&s->lock);
        s->tx_lead_ms = atoi(value);
        pthread_mutex_unlock(&s->lock);
        return RIG_OK;
    }

    if (s->started) { return -RIG_ECONF; }

    if (token == K4_PASSWORD)
    {
        if (strlen(value) >= sizeof(s->config->password_file)) { return -RIG_EINVAL; }

        strcpy(s->config->password_file, value);
        return RIG_OK;
    }

    if (token == K4_NET_PASSWORD)
    {
        if (strlen(value) >= sizeof(s->config->net_password)
                || strchr(value, '\r') || strchr(value, '\n')) { return -RIG_EINVAL; }

        OPENSSL_cleanse(s->config->net_password, sizeof(s->config->net_password));
        strcpy(s->config->net_password, value);
        return RIG_OK;
    }

    if (token == K4_SERIAL)
    {
        if (strlen(value) != 5 || strspn(value, "0123456789") != 5) { return -RIG_EINVAL; }

        strcpy(s->config->serial, value);
        return RIG_OK;
    }

    if ((token >= K4_TX_BACKLOG && token <= K4_LATENCY) || token == K4_RECORD)
    {
        char *end;
        errno = 0;
        long number = strtol(value, &end, 10);
        int low = token == K4_RECORD ? 2000 : token == K4_LATENCY ? -1 : token ==
                  K4_TX_BACKLOG ? 50
                  : token == K4_RX_BUFFER ? 1000 : 500;
        int high = token == K4_RECORD ? 10000 : token == K4_LATENCY ? 7 : token ==
                   K4_TX_BACKLOG ? K4_MAX_TX_BACKLOG_MS
                   : token == K4_RX_BUFFER ? 10000 : 5000;

        if (errno || end == value || *end || number < low || number > high) { return -RIG_EINVAL; }

        if (token == K4_RECORD) { s->config->record_ms = (int)number; }

        if (token == K4_TX_BACKLOG) { s->config->tx_backlog_ms = (int)number; }

        if (token == K4_TX_STALL) { s->config->tx_stall_ms = (int)number; }

        if (token == K4_RX_BUFFER) { s->config->rx_buffer_ms = (int)number; }

        if (token == K4_PTT_WAIT) { s->config->ptt_wait_ms = (int)number; }

        if (token == K4_LATENCY) { s->config->latency = (int)number; }

        return RIG_OK;
    }

    if (token == K4_AUDIO_FORMAT)
    {
        if (!strcmp(value, "em0") || !strcmp(value, "EM0") || !strcmp(value, "0"))
        { s->config->encode_mode = 0; }
        else if (!strcmp(value, "em1") || !strcmp(value, "EM1") || !strcmp(value, "1"))
        { s->config->encode_mode = 1; }
        else if (!strcmp(value, "em2") || !strcmp(value, "EM2") || !strcmp(value, "2"))
        {
#ifdef HAVE_K4_OPUS
            s->config->encode_mode = 2;
#else
            return -RIG_ENAVAIL;
#endif
        }
        else if (!strcmp(value, "em3") || !strcmp(value, "EM3") || !strcmp(value, "3"))
        {
#ifdef HAVE_K4_OPUS
            s->config->encode_mode = 3;
#else
            return -RIG_ENAVAIL;
#endif
        }
        else { return -RIG_EINVAL; }

        return RIG_OK;
    }

    if (token == K4_OPUS_BITRATE || token == K4_OPUS_TX_CHANNELS)
    {
        char *end;
        errno = 0;
        long number = strtol(value, &end, 10);
        int low = token == K4_OPUS_BITRATE ? 6000 : 1;
        int high = token == K4_OPUS_BITRATE ? 128000 : 2;

        if (errno || end == value || *end || number < low || number > high) { return -RIG_EINVAL; }

        if (token == K4_OPUS_BITRATE) { s->config->opus_bitrate = (int)number; }
        else { s->config->opus_tx_channels = (int)number; }

        return RIG_OK;
    }

    if (token == K4_AUDIO_TRANSPORT)
    {
        if (!strcmp(value, "same") || !strcmp(value, "SAME") || !strcmp(value, "0"))
        { s->config->audio_transport = K4_AUDIO_SAME; }
        else if (!strcmp(value, "tcp") || !strcmp(value, "TCP") || !strcmp(value, "1"))
        { s->config->audio_transport = K4_AUDIO_TCP; }
        else if (!strcmp(value, "udp") || !strcmp(value, "UDP") || !strcmp(value, "2"))
        { s->config->audio_transport = K4_AUDIO_UDP; }
        else { return -RIG_EINVAL; }

        return RIG_OK;
    }

    if (token == K4_TRANSPORT)
    {
        if (!strcmp(value, "tcp") || !strcmp(value, "TCP") || !strcmp(value, "0"))
        { s->udp = 0; }
        else if (!strcmp(value, "udp") || !strcmp(value, "UDP") || !strcmp(value, "1"))
        { s->udp = 1; }
        else { return -RIG_EINVAL; }

        return RIG_OK;
    }

    int n;

    if (!strcmp(value, "0") || (token == K4_RECEIVER && !strcmp(value, "Main"))) { n = 0; }
    else if (!strcmp(value, "1") || (token == K4_RECEIVER
                                     && !strcmp(value, "Sub"))) { n = 1; }
    else { return -RIG_EINVAL; }

    if (token == K4_TLS) { s->config->tls = n; }
    else if (token == K4_RECEIVER) { s->config->receiver = n; }
    else { return -RIG_EINVAL; }

    return RIG_OK;
}

static int k4_get_conf(RIG *rig, hamlib_token_t token, char *value)
{
    struct k4_session *s = session(rig);

    if (token == K4_NODELAY)
    {
        int enabled = 0;
        socklen_t length = sizeof(enabled);

        if (s->udp || s->fd == K4_INVALID_SOCKET
                || getsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, (char *)&enabled, &length))
        { return -RIG_ENAVAIL; }

        sprintf(value, "%d", enabled);
    }
    else if (token == K4_TX_LEAD)
    {
        pthread_mutex_lock(&s->lock);
        sprintf(value, "%d", s->tx_lead_ms);
        pthread_mutex_unlock(&s->lock);
    }
    else if (token == K4_RECORD) { sprintf(value, "%d", s->config->record_ms); }
    else if (token == K4_TX_BACKLOG) { sprintf(value, "%d", s->config->tx_backlog_ms); }
    else if (token == K4_TX_STALL) { sprintf(value, "%d", s->config->tx_stall_ms); }
    else if (token == K4_RX_BUFFER) { sprintf(value, "%d", s->config->rx_buffer_ms); }
    else if (token == K4_PTT_WAIT) { sprintf(value, "%d", s->config->ptt_wait_ms); }
    else if (token == K4_LATENCY) { sprintf(value, "%d", s->config->latency); }
    else if (token == K4_PASSWORD) { strcpy(value, s->config->password_file); }
    else if (token == K4_NET_PASSWORD) { return -RIG_ENAVAIL; }
    else if (token == K4_SERIAL) { strcpy(value, s->config->serial); }
    else if (token == K4_TLS) { sprintf(value, "%d", s->config->tls); }
    else if (token == K4_RECEIVER) { sprintf(value, "%d", s->config->receiver); }
    else if (token == K4_AUDIO_FORMAT) { sprintf(value, "em%d", s->config->encode_mode); }
    else if (token == K4_OPUS_BITRATE) { sprintf(value, "%d", s->config->opus_bitrate); }
    else if (token == K4_OPUS_TX_CHANNELS) { sprintf(value, "%d", s->config->opus_tx_channels); }
    else if (token == K4_TRANSPORT) { strcpy(value, s->udp ? "udp" : "tcp"); }
    else if (token == K4_AUDIO_TRANSPORT)
    {
        static const char *const names[] = { "same", "tcp", "udp" };
        strcpy(value, names[s->config->audio_transport]);
    }
    else { return -RIG_EINVAL; }

    return RIG_OK;
}

static int k4_get_conf2(RIG *rig, hamlib_token_t token, char *value, int length)
{
    char result[1024];

    if (length <= 0) { return -RIG_EINVAL; }

    int rc = k4_get_conf(rig, token, result);

    if (rc != RIG_OK) { return rc; }

    if (strlen(result) >= (size_t)length) { return -RIG_EINVAL; }

    strcpy(value, result);
    return RIG_OK;
}

static int check_routing(struct k4_session *s, int *sub_enabled)
{
    char value[32] = "";
    int rc = transaction_locked(s, "SB", value, sizeof(value), 1, 0, 0, 0);

    if (rc == RIG_OK)
    {
        *sub_enabled = sub_receiver_enabled(value);

        if (*sub_enabled < 0 || (!*sub_enabled && s->config->receiver)) { rc = -RIG_ECONF; }
        else
        {
            rc = transaction_locked(s, *sub_enabled ? "MX" : "FX", value, sizeof(value), 1, 0, 0, 0);

            if (rc == RIG_OK && strcmp(value, *sub_enabled ? "MXA.B" : "FX0"))
            { rc = -RIG_ECONF; }
        }
    }

    pthread_mutex_lock(&s->lock);
    trace_routing_locked(s, "query", rc, value);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int routing_unchanged(struct k4_session *s, int sub_enabled)
{
    int receiver_ok = 0, mix_ok = 0;

    for (size_t i = 0; i < s->cache_count; ++i)
    {
        if (!strcmp(s->cache[i].key, "SB"))
        { receiver_ok = sub_receiver_enabled(s->cache[i].value) == sub_enabled; }

        if (!strcmp(s->cache[i].key, sub_enabled ? "MX" : "FX"))
        { mix_ok = !strcmp(s->cache[i].value, sub_enabled ? "MXA.B" : "FX0"); }
    }

    return receiver_ok && mix_ok;
}

static int k4_tx_write_prepare(struct rig_stream *stream, int timeout_ms,
                               const struct rig_stream_write_info *info)
{
    struct k4_session *s = stream->backend_priv;

    if (info && (info->time_valid
                 || (info->flags & ~RIG_STREAM_TIME_FLAG_EOB)))
    {
        return -RIG_ENAVAIL;
    }

    int64_t start = now_ms();

    for (;;)
    {
        pthread_mutex_lock(&s->lock);

        if (s->error || s->stop || s->tx != stream)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend TX write failed: session_error=%d stopped=%d "
                      "stream_current=%d stall_ms=%lld; close the failed stream before retrying\n",
                      s->error, s->stop, s->tx == stream, (long long)(now_ms() - start));
            pthread_mutex_unlock(&s->lock);
            return -RIG_EIO;
        }

        if (s->authority)
        {
            pthread_mutex_lock(&stream->ringbuf.lock);
            /* Keep a slot for a drain racing the final EOB write. */
            int full = stream->tx_target_count >= RIG_STREAM_TX_TARGET_DEPTH - 1;
            int closing = stream->ringbuf.closing;
            pthread_mutex_unlock(&stream->ringbuf.lock);

            if (closing || !full)
            {
                pthread_mutex_unlock(&s->lock);
                return closing ? -RIG_ENAVAIL : RIG_OK;
            }

            int64_t now = now_ms();

            if (timeout_ms >= 0 && now >= start + timeout_ms)
            {
                pthread_mutex_unlock(&s->lock);
                return -RIG_ETIMEOUT;
            }

            int64_t wake = now + 10;

            if (timeout_ms >= 0 && wake > start + timeout_ms) { wake = start + timeout_ms; }

            wait_changed_until(s, wake);
            pthread_mutex_unlock(&s->lock);
            continue;
        }

        if (s->tx_confirmation != K4_TX_UNCONFIRMED && timeout_ms != 0)
        {
            int64_t deadline = start + s->config->ptt_wait_ms;

            if (timeout_ms > 0 && start + timeout_ms < deadline) { deadline = start + timeout_ms; }

            if (now_ms() < deadline)
            {
                wait_changed_until(s, deadline);
                pthread_mutex_unlock(&s->lock);
                continue;
            }

            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend TX confirmation wait expired: stall_ms=%lld budget_ms=%d; no audio accepted\n",
                      (long long)(now_ms() - start), s->config->ptt_wait_ms);
            pthread_mutex_unlock(&s->lock);
            return -RIG_ETIMEOUT;
        }

        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX write rejected: CAT PTT ON has not been "
                  "confirmed or was revoked; no audio accepted stall_ms=%lld\n",
                  (long long)(now_ms() - start));
        pthread_mutex_unlock(&s->lock);
        return -RIG_ERJCTED;
    }
}

static int k4_passive_drain(RIG *rig, struct rig_stream *stream,
                            int timeout_ms);

static int open_audio_stream(RIG *rig, struct rig_stream *stream,
                             struct k4_session *route)
{
    struct k4_session *control = session(rig);
    struct k4_session *s = audio_session(control);
    int rx = stream->type == RIG_STREAM_TYPE_AUDIO_RX;

    if (!rx && stream->type != RIG_STREAM_TYPE_AUDIO_TX) { return -RIG_ENAVAIL; }

    if (!rx && (s != control || s->udp)) { return -RIG_ENAVAIL; }

    if (!rx && !s->tx_queue_available) { return -RIG_ENAVAIL; }

    if (!rx && PTTPORT(rig)->type.ptt != RIG_PTT_RIG
            && PTTPORT(rig)->type.ptt != RIG_PTT_RIG_MICDATA)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX audio requires CAT PTT: select CAT instead of VOX, "
                  "DTR, or RTS in the application (ptt_type=%d stall_ms=0)\n",
                  PTTPORT(rig)->type.ptt);
        return -RIG_ECONF;
    }

    if (stream->backend_config.format != session_pcm_format(s)
            || stream->backend_config.sample_rate != 12000
            || stream->backend_config.channels != (rx ? 1 : session_tx_channels(s)))
    { return -RIG_EINVAL; }

    int sub_enabled = 0;
    int rc = RIG_OK;

    if (rx) { rc = check_routing(route, &sub_enabled); }

    if (rc != RIG_OK) { return rc; }

    if (control != s) { pthread_mutex_lock(&control->lock); }

    pthread_mutex_lock(&s->lock);
    if (s->error || !s->started || s->stop || route->error || route->stop) { rc = -RIG_EIO; }
    else if (!rx && (s->tx_recovery || s->audio_wire_size)) { rc = -RIG_ENAVAIL; }
    else if (rx && !routing_unchanged(s, sub_enabled))
    { rc = -RIG_ECONF; trace_routing_locked(s, "cache recheck", rc, NULL); }
    else if (rx ? s->rx != NULL : s->tx != NULL) { rc = -RIG_ECONF; }
    else
    {
        size_t minimum = rx ? (size_t)s->config->rx_buffer_ms *
                         stream->config.sample_rate
                         * stream->frame_bytes / 1000 : 0;

        if (!rx && s->config->encode_mode >= 2)
        {
            minimum = K4_TX_SAMPLES * (size_t)stream->frame_bytes;
        }

        if (stream->ringbuf.capacity < minimum)
        {
            size_t capacity = stream->ringbuf.capacity;

            while (capacity < minimum) { capacity *= 2; }

            unsigned char *buffer = malloc(capacity);

            if (!buffer) { rc = -RIG_ENOMEM; goto done; }

            free(stream->ringbuf.buffer);
            stream->ringbuf.buffer = buffer;
            stream->ringbuf.capacity = capacity;
        }

        if (rx)
        {
            if (s->config->encode_mode >= 2)
            {
#ifdef HAVE_K4_OPUS
                int opus_err = 0;
                OpusDecoder *dec = opus_decoder_create(12000, 2, &opus_err);

                if (!dec || opus_err != OPUS_OK)
                {
                    if (dec) { opus_decoder_destroy(dec); }

                    rc = -RIG_EIO;
                    goto done;
                }

                s->rx_opus = dec;
#else
                rc = -RIG_ENAVAIL;
                goto done;
#endif
            }

            s->rx = stream; s->rx_route_valid = 1; s->rx_sub_enabled = sub_enabled;
            s->rx_sequence_valid = 0; s->rx_position = 0; s->rx_last_anchor = 0;
            s->rx_encoding_deadline = 0;
        }
        else
        {
            if (s->config->encode_mode >= 2)
            {
#ifdef HAVE_K4_OPUS
                int opus_err = 0;
                OpusEncoder *enc = opus_encoder_create(12000, s->config->opus_tx_channels,
                                                       OPUS_APPLICATION_VOIP, &opus_err);

                if (!enc || opus_err != OPUS_OK)
                {
                    if (enc) { opus_encoder_destroy(enc); }

                    rc = -RIG_EIO;
                    goto done;
                }

                opus_encoder_ctl(enc, OPUS_SET_BITRATE(s->config->opus_bitrate));
                s->tx_opus = enc;
#else
                rc = -RIG_ENAVAIL;
                goto done;
#endif
            }

            s->tx = stream;
            s->last_drain_target = 0;
            s->tx_new_burst = 0;
            s->next_audio = 0;
            memset(&s->tx_lead, 0, sizeof(s->tx_lead));
            s->tx_lead.lead_ms = s->tx_lead_ms;
            s->audio_lead_deadline_ms = 0;
            s->audio_attempt_ms = 0;
            s->tx_stalled_since = 0;
            s->tx_sent_samples = s->tx_dropped_samples = s->tx_retired_samples = 0;
            stream->tx_write_prepare = k4_tx_write_prepare;
            stream->tx_drain_passive = k4_passive_drain;
        }

        stream->backend_priv = s;
        stream->vfo = rx ? (s->config->receiver ? RIG_VFO_B : RIG_VFO_A) : RIG_VFO_NONE;
    }

done:
    pthread_mutex_unlock(&s->lock);

    if (control != s) { pthread_mutex_unlock(&control->lock); }

    return rc;
}

static int k4_stream_open(RIG *rig, struct rig_stream *stream)
{
    struct k4_session *control = session(rig);

    struct k4_session *route = control->udp ? audio_session(control) : control;

    /* Serialize route-changing CAT commands with both the ordered queries and
     * the publication of the stream. Always take the control lock first. */
    pthread_mutex_lock(&control->transaction);

    if (route != control) { pthread_mutex_lock(&route->transaction); }

    int rc = open_audio_stream(rig, stream, route);

    if (route != control) { pthread_mutex_unlock(&route->transaction); }

    pthread_mutex_unlock(&control->transaction);
    return rc;
}

static int k4_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    struct k4_session *s = session(rig);
    (void)vfo;

    if (ptt != RIG_PTT_OFF && ptt != RIG_PTT_ON && ptt != RIG_PTT_ON_DATA) { return -RIG_EINVAL; }

    /* A delayed UDP TX command could arrive after a confirmed unkey. */
    if (ptt != RIG_PTT_OFF && s->udp) { return -RIG_ENAVAIL; }

    rig_invalidate_cache_ptt(rig);
    rig_invalidate_cache_vfo(rig);

    if (ptt == RIG_PTT_OFF)
    {
        /* Cancellation cannot wait behind an outstanding CAT reply. */
        pthread_mutex_lock(&s->lock);
        s->tx_confirmation = K4_TX_UNCONFIRMED;
        ++s->generation;
        s->authority = 0;

        if (s->tx)
        {
            stream_mark_failed(s->tx, RIG_COMM_REASON_NONE);
            stream_ringbuf_reset(&s->tx->ringbuf);
        }

        pthread_mutex_unlock(&s->lock);
    }

    pthread_mutex_lock(&s->ptt_lock);
    pthread_mutex_lock(&s->transaction);
    pthread_mutex_lock(&s->lock);
    int rc = s->error ? s->error : !s->started || s->stop ? -RIG_ENAVAIL : RIG_OK;

    if (rc == RIG_OK && s->tx_recovery)
    {
        if (ptt == RIG_PTT_OFF && s->tx_recovery == K4_RECOVERY_BLOCKED)
        {
            s->tx_recovery = K4_RECOVERY_RX;
            s->recovery_deadline = now_ms() + K4_TIMEOUT_MS;
        }

        rc = ptt == RIG_PTT_OFF ? wait_recovery_locked(s) : -RIG_ENAVAIL;
        pthread_mutex_unlock(&s->lock);
        pthread_mutex_unlock(&s->transaction);
        pthread_mutex_unlock(&s->ptt_lock);
        return rc;
    }

    if (rc == RIG_OK && ptt != RIG_PTT_OFF && s->authority)
    {
        pthread_mutex_unlock(&s->lock);
        pthread_mutex_unlock(&s->transaction);
        pthread_mutex_unlock(&s->ptt_lock);
        return RIG_OK;
    }

    unsigned generation = s->generation;
    s->authority = 0;

    if (rc == RIG_OK && ptt != RIG_PTT_OFF && s->tx)
    {
        pthread_mutex_lock(&s->tx->ringbuf.lock);

        if (s->tx->ringbuf.failed || s->tx->ringbuf.closing) { rc = -RIG_ENAVAIL; }

        pthread_mutex_unlock(&s->tx->ringbuf.lock);
    }

    if (rc == RIG_OK)
    {
        if (ptt != RIG_PTT_OFF)
        {
            s->tx_confirmation = K4_TX_CONFIRMING;
            s->need_rx = 1;
            s->tx_generation = s->generation;
        }

        s->retained = 0;
        strcpy(s->command, ptt == RIG_PTT_OFF ? "RX" : "TX");
        s->expected[0] = 0;
        s->pending = 1;
        s->sent = 0;
        s->command_deadline = now_ms() + K4_TIMEOUT_MS;
        s->barrier = 0;

        while (s->pending && !s->error)
            if (wait_changed_until(s, s->command_deadline) == ETIMEDOUT && s->pending)
            { expire_command_locked(s); break; }

        rc = s->result;
    }

    pthread_mutex_unlock(&s->lock);
    pthread_mutex_unlock(&s->transaction);
    char state[16];
    int64_t transition_start = now_ms();
    int64_t transition_deadline = transition_start + s->config->ptt_wait_ms;

    /* R37 can echo TX before TQ reports the completed state transition. */
    while (rc == RIG_OK)
    {
        pthread_mutex_lock(&s->lock);
        int cancelled = generation != s->generation || s->stop || s->error;
        pthread_mutex_unlock(&s->lock);

        if (cancelled) { rc = -RIG_ENAVAIL; break; }

        rc = k4_network_query_fresh(rig, "TQX", state, sizeof(state));

        if (rc != RIG_OK) { break; }

        int observed = !strcmp(state, "TQ0") ? 0 : !strcmp(state, "TQ1") ? 1 : -1;
        rig_debug(RIG_DEBUG_VERBOSE, "K4 PTT readback: requested=%d observed=%d\n",
                  ptt != RIG_PTT_OFF, observed);

        /* Confirmed RX is safe even when the bounded query finishes after the poll window. */
        if (observed == (ptt != RIG_PTT_OFF)
                && (ptt == RIG_PTT_OFF || now_ms() < transition_deadline)) { break; }

        if (observed < 0 || now_ms() >= transition_deadline)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "K4 backend TX PTT mismatch: requested=%d observed=%d stall_ms=%lld; audio authority withheld\n",
                      ptt != RIG_PTT_OFF, observed, (long long)(now_ms() - transition_start));

            if (observed != 0)
            {
                pthread_mutex_lock(&s->lock);
                s->need_rx = 1;
                pthread_mutex_unlock(&s->lock);
            }

            rc = observed < 0 ? -RIG_EPROTO : -RIG_ETIMEOUT;
            break;
        }

        k4_sleep_ms(10);
    }

    pthread_mutex_lock(&s->lock);
    s->tx_confirmation = K4_TX_UNCONFIRMED;

    if (rc == RIG_OK && (generation != s->generation || s->stop || s->error)) { rc = -RIG_ENAVAIL; }

    if (rc == RIG_OK)
    {
        s->authority = ptt != RIG_PTT_OFF;

        if (ptt == RIG_PTT_OFF) { s->need_rx = 0; }
    }
    else
    {
        s->authority = 0;

        if (s->tx)
        {
            stream_mark_failed(s->tx, RIG_COMM_REASON_NONE);
            stream_ringbuf_reset(&s->tx->ringbuf);
        }
    }

    pthread_cond_broadcast(&s->changed);
    int recover_rx = rc != RIG_OK && !s->error && !s->stop && s->need_rx;
    pthread_mutex_unlock(&s->lock);

    if (recover_rx)
    {
        /* A valid readback mismatch must leave the control path available for RX. */
        int off_result = transaction(session(rig), "RX", NULL, 0, 0, 1, 0, 0);

        if (off_result == RIG_OK) { off_result = k4_network_query_fresh(rig, "TQX", state, sizeof(state)); }

        int confirmed = off_result == RIG_OK && !strcmp(state, "TQ0");
        rig_debug(RIG_DEBUG_ERR,
                  "K4 backend TX PTT failure recovery: RX result=%d confirmed_off=%d stall_ms=%lld\n",
                  off_result, confirmed, (long long)(now_ms() - transition_start));
        pthread_mutex_lock(&s->lock);

        if (confirmed) { s->need_rx = 0; }

        pthread_mutex_unlock(&s->lock);
    }

    pthread_mutex_unlock(&s->ptt_lock);
    return rc;
}

static int k4_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    if (func == RIG_FUNC_VOX || func == RIG_FUNC_NB)
    {
        int rc = k4_resolve_current(rig, &vfo);

        if (rc != RIG_OK) { return rc; }
    }

    if (func != RIG_FUNC_DUAL_WATCH) { return k4_caps.get_func(rig, vfo, func, status); }
    if (!status) { return -RIG_EINVAL; }

    char reply[16];
    int rc = k4_network_transaction(rig, "SB", reply, sizeof(reply));

    if (rc != RIG_OK) { return rc; }

    int enabled = sub_receiver_enabled(reply);

    if (enabled < 0) { return -RIG_EPROTO; }

    *status = enabled;
    return RIG_OK;
}

static int k4_net_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq,
                                     rmode_t mode, pbwidth_t width)
{
    if (session(rig)->udp) { return -RIG_ENAVAIL; }

    struct rig_cache_routing_snapshot routing;
    rig_get_cache_routing_snapshot(rig, &routing);

    if (routing.ptt != RIG_PTT_OFF) { return rig_set_split_freq(rig, vfo, freq); }

    return k4_caps.set_split_freq_mode(rig, RIG_VFO_B, freq, mode, width);
}

static int k4_net_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                                 pbwidth_t width)
{
    if (session(rig)->udp) { return -RIG_ENAVAIL; }

    return k4_caps.set_split_mode(rig, vfo, mode, width);
}

static int k4_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    char state[16];
    (void)vfo;
    int rc = k4_network_query_fresh(rig, "TQX", state, sizeof(state));

    if (rc != RIG_OK) { return rc; }

    if (!strcmp(state, "TQ0")) { *ptt = RIG_PTT_OFF; }
    else if (!strcmp(state, "TQ1")) { *ptt = RIG_PTT_ON; }
    else { return -RIG_EPROTO; }

    return RIG_OK;
}

struct k4_gain_control
{
    setting_t level;
    const char *command;
    unsigned maximum;
};

static const struct k4_gain_control gain_controls[] =
{
    {RIG_LEVEL_AF, "AG", 60},
    {RIG_LEVEL_RF, "RG", 60},
    {RIG_LEVEL_MICGAIN, "MG", 80},
    {RIG_LEVEL_COMP, "CP", 30},
    {RIG_LEVEL_SQL, "SQ", 40},
    {0}
};

static const struct k4_gain_control *gain_control(setting_t level)
{
    for (const struct k4_gain_control *gain = gain_controls; gain->command; ++gain)
    {
        if (gain->level == level)
        {
            return gain;
        }
    }

    return NULL;
}

static int k4_resolve_current(RIG *rig, vfo_t *vfo)
{
    if (*vfo == RIG_VFO_CURR || *vfo == RIG_VFO_VFO)
    {
        int age, timeout;
        rig_get_cached_vfo(rig, vfo, &age, &timeout);

        if (*vfo == RIG_VFO_CURR || *vfo == RIG_VFO_VFO || *vfo == RIG_VFO_NONE)
        {
            return rig_get_vfo(rig, vfo);
        }
    }

    return RIG_OK;
}

static int k4_net_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    int rc = k4_resolve_current(rig, &vfo);
    return rc == RIG_OK ? k4_caps.set_freq(rig, vfo, freq) : rc;
}

static int k4_net_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    int rc = k4_resolve_current(rig, &vfo);
    return rc == RIG_OK ? k4_caps.set_mode(rig, vfo, mode, width) : rc;
}

static int k4_net_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    int rc = k4_resolve_current(rig, &vfo);
    return rc == RIG_OK ? k4_caps.get_mode(rig, vfo, mode, width) : rc;
}

static int k4_receiver(RIG *rig, vfo_t vfo, const char **suffix)
{
    int rc = k4_resolve_current(rig, &vfo);

    if (rc != RIG_OK) { return rc; }

    switch (k4_receiver_vfo(rig, vfo))
    {
    case RIG_VFO_A:
        *suffix = "";
        return RIG_OK;

    case RIG_VFO_B:
        *suffix = "$";
        return RIG_OK;

    default:
        return -RIG_ENTARGET;
    }
}

static int k4_gain_command(RIG *rig, vfo_t vfo, const struct k4_gain_control *gain,
                           char command[4])
{
    const char *suffix = "";

    if (gain->level != RIG_LEVEL_MICGAIN && gain->level != RIG_LEVEL_COMP)
    {
        int rc = k4_receiver(rig, vfo, &suffix);

        if (rc != RIG_OK) { return rc; }
    }

    snprintf(command, 4, "%s%s", gain->command, suffix);
    return RIG_OK;
}

static int k4_parse_gain(const char *command, const char *reply,
                          unsigned maximum, int rf, unsigned *magnitude)
{
    size_t prefix = strlen(command);

    if (strlen(reply) != prefix + 3 || strncmp(reply, command, prefix)
            || (rf && reply[prefix] != '-')) { return -RIG_EPROTO; }

    const char *digits = reply + prefix + rf;

    if (strspn(digits, "0123456789") != 3u - rf) { return -RIG_EPROTO; }

    *magnitude = (unsigned)atoi(digits);
    return *magnitude <= maximum ? RIG_OK : -RIG_EPROTO;
}

static int k4_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    if (func == RIG_FUNC_NB)
    {
        int rc = k4_resolve_current(rig, &vfo);

        if (rc != RIG_OK) { return rc; }
    }

    if (func != RIG_FUNC_MUTE) { return k4_caps.set_func(rig, vfo, func, status); }

    struct k4_session *s = session(rig);

    if (s->udp) { return -RIG_ENAVAIL; }

    rig_lock(rig, 1);
    char command[4];
    int rc = k4_gain_command(rig, vfo, gain_control(RIG_LEVEL_AF), command);

    if (rc == RIG_OK)
    {
        char reply[16];
        unsigned gain = 0;
        pthread_mutex_lock(&s->transaction);

        if (command[2] == '$')
        {
            rc = transaction_locked(s, "BL", reply, sizeof(reply), 1, 0, K4_FIRST_REPLY, 0);

            if (rc == RIG_OK)
            {
                if (strlen(reply) != 6 || (reply[2] != '0' && reply[2] != '1')
                        || (reply[3] != '+' && reply[3] != '-')
                        || strspn(reply + 4, "0123456789") != 2) { rc = -RIG_EPROTO; }
                else if (reply[2] == '1') { rc = -RIG_ENAVAIL; }
            }
        }

        if (rc == RIG_OK)
        { rc = transaction_locked(s, command, reply, sizeof(reply), 1, 0, K4_FIRST_REPLY, 0); }

        if (rc == RIG_OK) { rc = k4_parse_gain(command, reply, 60, 0, &gain); }

        if (rc == RIG_OK && (gain == 0) != (status != 0))
        {
            char setter[8];
            snprintf(setter, sizeof(setter), "%s%s", command, status ? "000" : "/");
            rc = transaction_locked(s, setter, NULL, 0, 0, 0, K4_FIRST_REPLY, 0);

            if (rc == RIG_OK)
            { rc = transaction_locked(s, command, reply, sizeof(reply), 1, 0, K4_RETAINED_REPLY, 0); }

            if (rc == RIG_OK) { rc = k4_parse_gain(command, reply, 60, 0, &gain); }

            if (rc == RIG_OK && (gain == 0) != (status != 0)) { rc = -RIG_ERJCTED; }
        }

        pthread_mutex_unlock(&s->transaction);
    }

    rig_lock(rig, 0);
    return rc;
}

static int k4_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *value)
{
    const struct k4_gain_control *gain = gain_control(level);

    if (gain)
    {
        char command[4], reply[16];
        int rc = k4_gain_command(rig, vfo, gain, command);
        if (rc != RIG_OK) { return rc; }

        rc = k4_network_query_fresh(rig, command, reply, sizeof(reply));
        if (rc != RIG_OK) { return rc; }

        int rf = level == RIG_LEVEL_RF;
        unsigned magnitude;
        rc = k4_parse_gain(command, reply, gain->maximum, rf, &magnitude);
        if (rc != RIG_OK) { return rc; }

        /* RG specifies attenuation below maximum RF gain. */
        value->f = (float)(rf ? gain->maximum - magnitude : magnitude) / gain->maximum;
        return RIG_OK;
    }

    return k4_caps.get_level(rig, vfo, level, value);
}

static int k4_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t value)
{
    const struct k4_gain_control *gain = gain_control(level);

    if (gain)
    {
        if (!isfinite(value.f) || value.f < 0 || value.f > 1) { return -RIG_EINVAL; }

        int rf = level == RIG_LEVEL_RF;
        unsigned units = (unsigned)((rf ? 1.0 - value.f : value.f) * gain->maximum + 0.5);
        char prefix[4], command[16];
        int rc = k4_gain_command(rig, vfo, gain, prefix);
        if (rc != RIG_OK) { return rc; }

        snprintf(command, sizeof(command), rf ? "%s-%02u" : "%s%03u", prefix, units);
        return k4_network_transaction(rig, command, NULL, 0);
    }

    return k4_caps.set_level(rig, vfo, level, value);
}

static int k4_stream_close(RIG *rig, struct rig_stream *stream)
{
    struct k4_session *s = stream->backend_priv;
    pthread_mutex_lock(&s->lock);
    pthread_mutex_lock(&stream->ringbuf.lock);
    rig_debug(RIG_DEBUG_VERBOSE,
              "K4 backend %s close: sent_samples=%llu dropped_samples=%llu produced_bytes=%llu "
              "gap_silence=%llu unsized_gaps=%u overruns=%d receive_stall_ms=%lld tx_stall_ms=%lld\n",
              s->tx == stream ? "TX" : "RX",
              (unsigned long long)(s->tx == stream ? s->tx_sent_samples : s->rx_position),
              (unsigned long long)(s->tx == stream ? s->tx_dropped_samples :
                                   stream->dropped_samples_gap),
              (unsigned long long)stream->ringbuf.write_total,
              (unsigned long long)stream->concealed_samples_gap, stream->gaps_unknown,
              (int)stream->ringbuf.overrun_count, (long long)(now_ms() - s->last_receive),
              (long long)(s->tx_stalled_since ? now_ms() - s->tx_stalled_since : 0));
    pthread_mutex_unlock(&stream->ringbuf.lock);
    int tx_error = s->tx == stream ? s->error : RIG_OK;
    int owned_tx = s->tx == stream && s->authority;
    int join_recovery = s->tx == stream && s->tx_recovery;

    if (s->tx == stream && s->audio_wire_size)
    {
        int64_t deadline = s->audio_write_started + s->config->record_ms;

        while (s->audio_wire_size && !s->error && !s->stop)
        {
            if (wait_changed_until(s, deadline) == ETIMEDOUT && s->audio_wire_size)
            { fail_locked(s, -RIG_ETIMEOUT); break; }
        }

        tx_error = s->error;
    }

    if (s->rx == stream)
    {
        s->rx = NULL;
        s->rx_encoding_deadline = 0;
        s->rx_sequence_valid = 0;
#ifdef HAVE_K4_OPUS

        if (s->rx_opus) { opus_decoder_destroy(s->rx_opus); s->rx_opus = NULL; }

#endif
    }

    if (s->tx == stream)
    {
        s->tx = NULL;
        s->authority = 0;
        ++s->generation;
#ifdef HAVE_K4_OPUS

        if (s->tx_opus) { opus_encoder_destroy(s->tx_opus); s->tx_opus = NULL; }

#endif
    }

    stream->tx_write_prepare = NULL;
    stream->backend_priv = NULL;
    int rc = join_recovery ? wait_recovery_locked(s) : tx_error;
    pthread_mutex_unlock(&s->lock);
    return owned_tx ? k4_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) : rc;
}

static int drain_tx(struct rig_stream *stream, int timeout_ms, int finish)
{
    if (stream->type == RIG_STREAM_TYPE_AUDIO_RX) { return RIG_OK; }

    struct k4_session *s = stream->backend_priv;

    int64_t deadline = now_ms() + timeout_ms;
    pthread_mutex_lock(&s->lock);
    pthread_mutex_lock(&stream->ringbuf.lock);
    uint64_t target = stream->ringbuf.write_total / (uint64_t)stream->frame_bytes;

    if (finish && target > s->last_drain_target)
    {
        struct rig_stream_tx_target end = { .sample_index = target,
            .flags = RIG_STREAM_TIME_FLAG_EOB
        };
        stream_push_tx_target_locked(stream, &end);
        s->last_drain_target = target;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);
    int rc = RIG_OK;

    for (;;)
    {
        if (!stream->active) { rc = -RIG_ENAVAIL; break; }

        if (s->error || s->stop || !s->authority || s->tx != stream)
        { rc = -RIG_EIO; break; }

        /* A later drop can retire while an earlier TLS record is unfinished. */
        if (s->tx_retired_samples >= target
                && (!s->audio_wire_size || s->audio_start_index >= target)) { break; }

        int64_t now = now_ms();

        if (timeout_ms >= 0 && now >= deadline) { rc = -RIG_ETIMEOUT; break; }

        /* The frontend closes its lifetime guard before entering backend close. */
        int64_t wake = now + 10;
        wait_changed_until(s, timeout_ms >= 0 && deadline < wake ? deadline : wake);
    }

    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int k4_passive_drain(RIG *rig, struct rig_stream *stream, int timeout_ms)
{
    (void)rig;
    return drain_tx(stream, timeout_ms, 0);
}

static int k4_stream_drain(RIG *rig, struct rig_stream *stream, int timeout_ms)
{
    (void)rig;
    return drain_tx(stream, timeout_ms, 1);
}

void k4_network_register(void)
{
    k4net_caps = k4_caps;
    k4net_caps.rig_model = RIG_MODEL_K4NET;
    k4net_caps.macro_name = "RIG_MODEL_K4NET";
    k4net_caps.model_name = "K4 network (experimental)";
    k4net_caps.version = "20261206.1";
    k4net_caps.status = RIG_STATUS_ALPHA;
    k4net_caps.port_type = RIG_PORT_CUSTOM;
    k4net_caps.rig_init = k4_init;
    k4net_caps.rig_cleanup = k4_cleanup;
    k4net_caps.rig_open = k4_open;
    k4net_caps.rig_close = k4_close;
    k4net_caps.cfgparams = k4_config;
    k4net_caps.set_conf = k4_set_conf;
    k4net_caps.get_conf = k4_get_conf;
    k4net_caps.get_conf2 = k4_get_conf2;
    k4net_caps.set_ptt = k4_set_ptt;
    k4net_caps.get_ptt = k4_get_ptt;
    k4net_caps.dcd_type = RIG_DCD_NONE;
    k4net_caps.get_dcd = NULL;
    k4net_caps.set_freq = k4_net_set_freq;
    k4net_caps.set_mode = k4_net_set_mode;
    k4net_caps.get_mode = k4_net_get_mode;
    k4net_caps.set_split_mode = k4_net_set_split_mode;
    k4net_caps.set_split_freq_mode = k4_net_set_split_freq_mode;
    k4net_caps.set_func = k4_set_func;
    k4net_caps.get_func = k4_get_func;
    k4net_caps.set_level = k4_set_level;
    k4net_caps.get_level = k4_get_level;
    k4net_caps.extlevels = k4_net_ext_levels;
    k4net_caps.extparms = k4_net_ext_parms;
    freq_range_t *const ranges[] = {k4net_caps.rx_range_list1, k4net_caps.rx_range_list2,
                                    k4net_caps.tx_range_list1, k4net_caps.tx_range_list2, NULL};
    for (size_t i = 0; ranges[i]; ++i)
    {
        for (freq_range_t *r = ranges[i]; !RIG_IS_FRNG_END(*r); ++r)
        {
            r->ant &= ~RIG_ANT_4;
        }
    }
    k4net_caps.has_set_level &= ~(RIG_LEVEL_NR | RIG_LEVEL_ATT);
    k4net_caps.has_get_level &= ~(RIG_LEVEL_NR | RIG_LEVEL_ATT | RIG_LEVEL_ALC);
    memset(k4net_caps.attenuator, 0, sizeof(k4net_caps.attenuator));
    for (const struct k4_gain_control *gain = gain_controls; gain->command; ++gain)
    {
        int index = rig_setting2idx(gain->level);
        k4net_caps.level_gran[index].step.f = 1.0f / gain->maximum;
    }
    k4net_caps.send_morse = NULL;
    k4net_caps.wait_morse = NULL;
    k4net_caps.stop_morse = NULL;
    k4net_caps.send_voice_mem = NULL;
    k4net_caps.stop_voice_mem = NULL;
    k4net_caps.morse_qsize = 0;
    memset(k4net_caps.chan_list, 0, sizeof(k4net_caps.chan_list));
    k4net_caps.has_get_func &= ~(RIG_FUNC_SEND_MORSE | RIG_FUNC_MUTE | RIG_FUNC_APF);
    k4net_caps.has_set_func &= ~(RIG_FUNC_TUNER | RIG_FUNC_VOX |
                                 RIG_FUNC_SEND_MORSE | RIG_FUNC_APF);
    k4net_caps.set_trn = NULL;
    k4net_caps.get_trn = NULL;
    k4net_caps.transceive = RIG_TRN_OFF;
    k4net_caps.vfo_ops &= ~RIG_OP_TUNE;
    k4net_caps.stream_caps = k4_stream_caps;
    k4net_caps.stream_open = k4_stream_open;
    k4net_caps.stream_close = k4_stream_close;
    k4net_caps.stream_drain = k4_stream_drain;
    rig_register(&k4net_caps);
}

#else

void k4_network_register(void) {}
int k4_network_transaction(RIG *rig, const char *command, char *reply,
                           size_t size)
{
    (void)rig; (void)command; (void)reply; (void)size;
    return -RIG_ENAVAIL;
}

int k4_network_query_fresh(RIG *rig, const char *command, char *reply,
                           size_t size)
{
    return k4_network_transaction(rig, command, reply, size);
}

int k4_network_query_retained(RIG *rig, const char *command, char *reply,
                              size_t size)
{
    return k4_network_transaction(rig, command, reply, size);
}

int k4_network_query_retained_until(RIG *rig, const char *command, char *reply,
                                    size_t size, int64_t deadline)
{
    (void)deadline;
    return k4_network_transaction(rig, command, reply, size);
}

#endif
