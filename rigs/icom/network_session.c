/*
 *  Hamlib Icom network backend - session and state machine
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

/* Icom network protocol Layer 2: session/state machine over the 3 UDP sockets. */
/* Runs the handshake, owns per-socket keepalive/retransmit threads, and bridges */
/* complete CI-V frames to the icom transaction layer. */

#include "hamlib/config.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>

#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#include <sys/socket.h>
#endif
#ifdef HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#include <arpa/inet.h>
#endif
#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif
#ifndef __MINGW32__
#include <fcntl.h>
#include <poll.h>
#endif

/* Windows has no BSD socket headers; pull in winsock the same way src/network.c
 * does, including the _WIN32_WINNT bump that inet_pton needs. */
#if defined(HAVE_WS2TCPIP_H) && !defined(HAVE_SYS_SOCKET_H)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#include <ws2tcpip.h>
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0502
#endif
#ifdef __MINGW32__
#include <winsock2.h>
#endif

/* Sockets are closed with closesocket() on Windows and close() elsewhere;
 * wrapped once so the three call sites stay readable. */
static void icom_network_session_close_fd(int fd)
{
#ifdef __MINGW32__
    closesocket(fd);
#else
    close(fd);
#endif
}

#include "hamlib/rig.h"
#include "network_proto.h"
#include "network_seqbuf.h"
#include "network_session.h"
#include "network_utils.h"

#define ICOM_NETWORK_SESSION_PACKET_MAX         2048
/* All a CI-V packet can carry: over the network a radio sends a whole scope
 * line as one frame (711 bytes on the IC-7760). */
#define ICOM_NETWORK_SESSION_CIV_FRAME_MAX \
    (ICOM_NETWORK_SESSION_PACKET_MAX - ICOM_NETWORK_CIV_LEN)
#define ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH   32
#define ICOM_NETWORK_SESSION_AUDIO_FRAME_MAX 1600
#define ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH 64
/* Audio reorder window geometry. The fastest audio flow is 16-bit stereo at
 * 48 kHz, three packets per 20 ms frame, i.e. 150 packets a second, so 256
 * positions cover the longest (1000 ms) window with room to spare. A forward
 * jump of more than MAX_GAP packets is treated as a restart, not a loss. */
#define ICOM_NETWORK_SESSION_AUDIO_REORDER_SLOTS 256
#define ICOM_NETWORK_SESSION_AUDIO_MAX_GAP       256
/* Packets per radio frame tracked for loss sizing (stereo LPCM16 needs 3). */
#define ICOM_NETWORK_SESSION_AUDIO_PHASES_MAX    8
/* Spacing of repeated audio retransmit requests: half the reorder window, so
 * even a short window gets a second attempt when the first resend is lost,
 * within these bounds. Measured on an IC-7610 over a LAN, resends mostly
 * arrive within 20 ms, so asking again sooner than that only duplicates. */
#define ICOM_NETWORK_SESSION_AUDIO_RETRANSMIT_MIN_MS 20

/* The audio receive loop never blocks longer than this, so it notices a stop
 * request and sends its pings without anything arriving. */
#define ICOM_NETWORK_SESSION_AUDIO_POLL_MS 50

#define ICOM_NETWORK_SESSION_IDLE_MS        100
#define ICOM_NETWORK_SESSION_PING_MS        500
/* audio stream pings fast, inside the TX freshness window */
#define ICOM_NETWORK_SESSION_AUDIO_PING_MS 100

/* CI-V stream-open drain: the radio flushes frames left undelivered by the
 * previous client as soon as a new stream opens; connect() discards them
 * until the response queue stays quiet for QUIET_MS (bounded by TOTAL_MS). */
#define ICOM_NETWORK_SESSION_CIV_DRAIN_QUIET_MS  50
#define ICOM_NETWORK_SESSION_CIV_DRAIN_TOTAL_MS 250
#define ICOM_NETWORK_SESSION_TOKEN_RENEW_MS 60000
#define ICOM_NETWORK_SESSION_RETRANSMIT_MS  100
#define ICOM_NETWORK_SESSION_PURGE_MS       10000
#define ICOM_NETWORK_SESSION_HANDSHAKE_TIMEOUT_MS 500
/* How long disconnect() keeps the threads alive after sending the stream
 * closes, so the radio's retransmit requests for those packets can still be
 * answered. Chosen to comfortably cover the radio's own retransmit latency
 * (observed well under 100 ms) without stalling rig_close(). */
#define ICOM_NETWORK_SESSION_DISCONNECT_GRACE_MS 300
/* Maximum wait on one socket when neither receive worker is running. */
#define ICOM_NETWORK_SESSION_CLOSE_POLL_MS 10
/* Auto-reconnect backoff. The radio holds a lost session's slot for its own
 * timeout, so the early retries are expected to fail; the ramp gets past that
 * quickly and then keeps trying indefinitely at the cap. */
#define ICOM_NETWORK_SESSION_RECONNECT_MIN_MS  1000
#define ICOM_NETWORK_SESSION_RECONNECT_MAX_MS 30000
#define ICOM_NETWORK_SESSION_HANDSHAKE_TRIES 20
/* Pause after a failed receive, so a socket that fails at once every time
 * does not spin its thread. */
#define ICOM_NETWORK_SESSION_RECV_ERROR_PAUSE_MS 10
/* Upper bound on a single recv() (see socket_open). */
#define ICOM_NETWORK_SESSION_RECV_GUARD_MS 100
#define ICOM_NETWORK_AUDIO_RETRY_MS 10

/* One UDP socket with its sequence bookkeeping. */
struct icom_network_session_socket
{
    int      fd;
    enum icom_network_socket_role role;  /* what this socket carries */
    struct icom_network_session *session;  /* owner */
    /* Health, stamped by whichever thread uses the socket and checked by the
     * control thread: the newest packet received, and the first hard send or
     * receive error since then (0 = none). */
    HAMLIB_ATOMIC int64_t last_heard_ms;
    HAMLIB_ATOMIC int64_t error_since_ms;
    uint32_t local_id;          /* our id, derived from the bound local address */
    uint32_t remote_id;         /* server's id, learned from first reply */
    uint16_t send_sequence;          /* next TRACKED data-packet sequence (the radio
                                   gap-tracks these; only data packets advance it) */
    uint16_t untracked_sequence;     /* sequence for untracked control/idle/ping packets,
                                   which must NOT advance the tracked send_sequence */
    struct icom_network_txbuf txbuf;
    struct icom_network_rxtrack rxtrack;
    HAMLIB_ATOMIC unsigned resyncs; /* times the missing set had to be abandoned */
    pthread_mutex_t lock;       /* guards send_sequence + txbuf + socket writes */
    pthread_t thread;
    HAMLIB_ATOMIC int thread_running;
    int fail_thread_start;
};

struct icom_network_session
{
    struct icom_network_session_config config;
    icom_network_async_cb async_cb;
    void *async_ctx;

    struct icom_network_session_socket control;
    struct icom_network_session_socket civ;
    struct icom_network_session_socket audio;

    /* handshake-derived state */
    uint16_t auth_inner_sequence;
    uint16_t token_request;
    uint32_t token;
    /* Liveness is per socket (see the socket's last_heard_ms): traffic on one
     * socket says nothing about another. lost is set once and never cleared
     * except by a successful reconnect. */
    HAMLIB_ATOMIC int lost;
    HAMLIB_ATOMIC unsigned loss_reason;   /* RIG_COMM_REASON_* */
    /* Why the previous connection ended, kept when a reconnect clears
     * loss_reason: it is what a stream from that connection reports. */
    unsigned previous_loss_reason;
    pthread_mutex_t loss_lock;  /* guards the generation and its health snapshot */
    pthread_mutex_t notify_lock; /* orders delivery of health callbacks */
    /* Bumped by every successful connect, under transport_lock for writing.
     * A stream belongs to the connection it started on; once this moves on,
     * the audio calls refuse it, so a stream from before a reconnect can never
     * read or send on the new connection's audio flow. */
    HAMLIB_ATOMIC unsigned generation;
    icom_network_lost_cb lost_cb;
    void *lost_ctx;
    icom_network_before_recovery_cb before_recovery_cb;
    void *before_recovery_ctx;

    pthread_t reconnect_thread;
    HAMLIB_ATOMIC int reconnect_running;
    /* Set by disconnect: stops the reconnect thread, including a handshake it
     * is in the middle of. */
    HAMLIB_ATOMIC int stop_reconnect;
    /* The reconnect thread replaces the sockets. The public calls that use
     * them hold this for reading; that replacement holds it for writing, so
     * no send lands on a descriptor that was closed or reused meanwhile. */
    pthread_rwlock_t transport_lock;

    uint8_t  radio_identity[16];  /* echoed back to select the radio */
    char     radio_name[33];      /* selected radio's name, as the server
                                     reported it; echoed on connect */
    HAMLIB_ATOMIC int tx_audio_available;  /* selected radio advertises a TX rate */
    uint16_t civ_server_port;
    uint16_t audio_server_port;
    uint16_t civ_local_port;
    uint16_t audio_local_port;
    uint16_t civ_send_sequence; /* counts CI-V frames, separate from the
                                   socket's packet sequence */
    uint8_t  radio_civ_addr;    /* radio's CI-V address, from capabilities;
                                   frames addressed to it are our own echoed
                                   commands and are dropped */

    /* CI-V receive queue (complete FE FE..FD frames) */
    pthread_mutex_t civ_rx_lock;
    pthread_cond_t  civ_rx_cond;
    struct
    {
        uint8_t data[ICOM_NETWORK_SESSION_CIV_FRAME_MAX];
        size_t  length;
    } civ_rx_q[ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH];
    int civ_rx_head, civ_rx_tail, civ_rx_count;

    /* audio receive queue (encoded codec payloads from the radio), each
     * carrying what was lost just before it */
    pthread_mutex_t audio_rx_lock;
    pthread_cond_t  audio_rx_cond;
    struct
    {
        uint8_t data[ICOM_NETWORK_SESSION_AUDIO_FRAME_MAX];
        size_t length;
        struct icom_network_audio_loss loss;
    } audio_rx_q[ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH];
    int audio_rx_head, audio_rx_tail, audio_rx_count;

    /* Audio sequence ordering; touched only by the audio thread, except the
     * statistics snapshot, which is copied under audio_rx_lock. */
    struct stream_reorder *audio_reorder;
    struct stream_reorder_stats audio_reorder_stats;
    /* Gaps released by the window, waiting for the payload they precede. */
    struct icom_network_audio_loss audio_pending_loss;
    /* The radio splits each 20 ms frame into the same run of packet sizes, so
     * a lost packet is sized from the last packet seen at the same position
     * (sequence modulo packets per frame). */
    uint32_t audio_phase_count;
    uint16_t audio_phase_bytes[ICOM_NETWORK_SESSION_AUDIO_PHASES_MAX];
    HAMLIB_ATOMIC int audio_active;
    uint16_t audio_send_sequence;
    int fail_next_audio_send;       /* Test fault, protected by audio.lock */
    struct icom_network_tx_test_io tx_test_io;
    int audio_tx_pending;           /* reserved sequence, still retrying */
    uint16_t audio_pending_sequence;
    uint64_t audio_tx_epoch;        /* current TX lifetime (audio.lock) */
    /* Streams using the audio flow. The flow runs while any are open and stops
     * with the last one; there is one receive queue, so at most one reader.
     * Starting and stopping the flow happens under transport_lock for reading,
     * which concurrent stream opens share, so this lock serialises the users
     * and the start/stop they cause. Taken after transport_lock. */
    pthread_mutex_t audio_state_lock;
    int audio_rx_users;
    int audio_tx_users;

    HAMLIB_ATOMIC int connected;
    HAMLIB_ATOMIC int stop;
#ifdef __MINGW32__
    int wsa_started;            /* this session's Winsock reference */
#endif
};

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static void icom_network_session_sleep_ms(int ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Connection id from a bound socket's local address. */
static uint32_t icom_network_session_local_id(int fd)
{
    struct sockaddr_in sa;
    socklen_t addr_length = sizeof(sa);
    uint8_t ip[4];

    memset(&sa, 0, sizeof(sa));

    if (getsockname(fd, (struct sockaddr *)&sa, &addr_length) != 0)
    {
        return 0;
    }

    memcpy(ip, &sa.sin_addr.s_addr, 4);
    return icom_network_make_id(ip, ntohs(sa.sin_port));
}

/* Create a UDP socket connected to host:port. */
static int icom_network_session_socket_open(struct icom_network_session_socket
        *s, const char *host, uint16_t port)
{
    struct sockaddr_in sa;
    int fd;

    fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0)
    {
        return -RIG_EIO;
    }

#ifdef SO_NOSIGPIPE
    /* Older macOS kernels honor the socket option even when the build SDK
     * also defines MSG_NOSIGNAL. */
    int enabled = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: SO_NOSIGPIPE failed (error %d)\n",
                  __func__, errno);
        icom_network_session_close_fd(fd);
        return -RIG_EIO;
    }

#endif

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);

    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1)
    {
        icom_network_session_close_fd(fd);
        return -RIG_EINVAL;
    }

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)
    {
        icom_network_session_close_fd(fd);
        return -RIG_EIO;
    }

    /* recv() is only called after the socket reports readable, but
     * "readable" can be a pending error -- the radio refusing a packet --
     * that a send() on another thread consumes first. recv() would then wait
     * for a packet that may never come, and a teardown would wait on that
     * thread for ever. Bound every recv(). */
    {
#ifdef __MINGW32__
        DWORD guard = ICOM_NETWORK_SESSION_RECV_GUARD_MS;
#else
        struct timeval guard;

        guard.tv_sec = 0;
        guard.tv_usec = ICOM_NETWORK_SESSION_RECV_GUARD_MS * 1000;
#endif

        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&guard,
                         sizeof(guard));
    }

    s->fd = fd;
    s->local_id = icom_network_session_local_id(fd);
    s->remote_id = 0;
    s->send_sequence =
        1;   /* tracked data sequence starts at 1: the radio expects the first DATA packet (login) at sequence 1 */
    icom_network_txbuf_init(&s->txbuf);
    icom_network_rxtrack_init(&s->rxtrack);
    /* The radio numbers a stream's tracked packets from 0 (the login response
     * on the control socket, the first CI-V frame on the CI-V socket). */
    icom_network_rxtrack_expect(&s->rxtrack, 0);
    s->thread_running = 0;
    s->last_heard_ms = icom_network_now_ms();
    s->error_since_ms = 0;

    return RIG_OK;
}

static void icom_network_session_socket_close(struct icom_network_session_socket
        *s)
{
    if (s->fd >= 0)
    {
        icom_network_session_close_fd(s->fd);
        s->fd = -1;
    }
}

static void icom_network_session_close_sockets(struct icom_network_session *s)
{
    icom_network_session_socket_close(&s->audio);
    icom_network_session_socket_close(&s->civ);
    icom_network_session_socket_close(&s->control);
}

static const char *icom_network_session_role_name(
    enum icom_network_socket_role role)
{
    switch (role)
    {
    case ICOM_NETWORK_ROLE_CIV: return "CI-V";

    case ICOM_NETWORK_ROLE_AUDIO: return "audio";

    default: return "control";
    }
}

/* The error of the socket call that just failed; read it before anything
 * else can overwrite it. */
static int icom_network_session_socket_error(void)
{
#ifdef __MINGW32__
    return WSAGetLastError();
#else
    return errno;
#endif
}

/* A momentary shortage (a full buffer, an interrupted call) passes by itself;
 * any other error means the socket is not working. */
static int icom_network_session_error_is_transient(int err)
{
#ifdef __MINGW32__
    return err == WSAEWOULDBLOCK || err == WSAEINTR || err == WSAENOBUFS
           || err == WSAETIMEDOUT;
#else
    return err == EAGAIN || err == EWOULDBLOCK || err == EINTR
           || err == ENOBUFS;
#endif
}

/* Record a failed send or receive. Only the first hard error since the last
 * packet received is kept, and logged; if the socket then stays silent for the
 * liveness timeout, the session is lost with SOCKET_ERROR. */
static void icom_network_session_note_error(
    struct icom_network_session_socket *sock, const char *what, int err)
{
    int64_t none = 0;

    if (icom_network_session_error_is_transient(err)) { return; }

    if (atomic_compare_exchange_strong(&sock->error_since_ms, &none,
                                       icom_network_now_ms()))
    {
        rig_debug(RIG_DEBUG_WARN, "%s: %s failed on the %s socket (error %d)\n",
                  __func__, what, icom_network_session_role_name(sock->role), err);
    }
}

static ssize_t icom_network_session_send_once(
    const struct icom_network_session_socket *sock, const uint8_t *packet,
    size_t length, int *error)
{
    int flags = 0;
#if defined(MSG_NOSIGNAL) && !defined(SO_NOSIGPIPE)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT) && !defined(__MINGW32__)
    if (sock->role == ICOM_NETWORK_ROLE_AUDIO) { flags |= MSG_DONTWAIT; }
#endif
    ssize_t w = send(sock->fd, (const char *)packet, length, flags);
    *error = w < 0 ? icom_network_session_socket_error() : 0;
    return w;
}

/* Put one packet on the wire. Returns RIG_OK when all of it went out; a
 * failure is noted against the socket's health. */
static int icom_network_session_send_raw(
    struct icom_network_session_socket *sock, const uint8_t *packet,
    size_t length)
{
    int error;
    ssize_t w = icom_network_session_send_once(sock, packet, length, &error);

    if (w == (ssize_t)length) { return RIG_OK; }

    icom_network_session_note_error(sock, "send", error);
    return -RIG_EIO;
}

/* Whether the socket has failed since the last packet it received. On a
 * connected UDP socket the kernel reports the radio refusing a packet on
 * whichever call comes next, which is usually the receive thread's, so a
 * sender cannot rely on its own send() failing. */
static int icom_network_session_socket_failing(
    const struct icom_network_session_socket *sock)
{
    return sock->error_since_ms != 0;
}

/* Send a fully-built packet while caller holds s->lock. */
static int icom_network_session_send_tracked_locked(
    struct icom_network_session_socket *s, const uint8_t *packet,
    size_t length, int trackable)
{
    if (trackable)
    {
        uint16_t sequence = icom_network_get_le16(packet + ICOM_NETWORK_OFF_SEQUENCE);

        /* Only the ability to answer a later retransmit request for this
         * sequence is lost; the send itself still goes ahead. Worth saying so,
         * because the symptom appears later and elsewhere -- as the radio
         * asking for a sequence we cannot produce. */
        if (icom_network_txbuf_add(&s->txbuf, sequence, packet, length,
                                   icom_network_now_ms()) != 0)
        {
            rig_debug(RIG_DEBUG_WARN,
                      "%s: sequence %u not retained for retransmit\n",
                      __func__, (unsigned)sequence);
        }
    }

    return icom_network_session_send_raw(s, packet, length);
}

/* Send a fully-built packet; track data packets for replay. */
static int icom_network_session_send_tracked(struct icom_network_session_socket
        *s, const uint8_t *packet,
        size_t length,
        int trackable)
{
    int ret;

    pthread_mutex_lock(&s->lock);
    ret = icom_network_session_send_tracked_locked(s, packet, length, trackable);
    pthread_mutex_unlock(&s->lock);

    return ret;
}

/* Build and send a tracked token packet atomically under control.lock so
 * send_sequence, auth_inner_sequence, and txbuf insertion stay ordered. */
static int icom_network_session_send_token(struct icom_network_session *s,
        uint8_t request_type,
        const uint8_t *authid)
{
    uint8_t packet[ICOM_NETWORK_TOKEN_LEN];
    uint16_t sequence;
    uint16_t inner;
    int packet_length;
    int ret;

    pthread_mutex_lock(&s->control.lock);

    if (s->token == 0)
    {
        pthread_mutex_unlock(&s->control.lock);
        return RIG_OK;
    }

    sequence = s->control.send_sequence++;
    inner = s->auth_inner_sequence++;
    packet_length = icom_network_packet_build_token(packet, sizeof(packet),
        request_type, inner, s->token_request, s->token, authid, sequence,
        s->control.local_id, s->control.remote_id);

    /* A pending renewal must not follow removal. The replay buffer retains
     * the removal packet with its original token for retransmission. */
    if (request_type == ICOM_NETWORK_TOKEN_REMOVE) { s->token = 0; }

    if (packet_length < 0)
    {
        pthread_mutex_unlock(&s->control.lock);
        return -RIG_EPROTO;
    }

    ret = icom_network_session_send_tracked_locked(&s->control, packet,
        (size_t)packet_length, 1);
    pthread_mutex_unlock(&s->control.lock);

    return ret;
}

/* Receive one packet with a timeout. Returns bytes, 0 on timeout, <0 error.
 * A failure is noted against the socket's health, and followed by a short
 * pause so a socket that fails at once every time cannot spin the caller. */
static int icom_network_session_recv_timeout(
    struct icom_network_session_socket *sock, uint8_t *buf,
    size_t buffer_length, int timeout_ms)
{
    int r, err;
    ssize_t got;

#ifdef __MINGW32__
    fd_set rfds;
    struct timeval tv;

    FD_ZERO(&rfds);
    FD_SET(sock->fd, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (long)(timeout_ms % 1000) * 1000;
    r = select(0, &rfds, NULL, NULL, &tv);
#else
    struct pollfd pfd = { sock->fd, POLLIN, 0 };
    r = poll(&pfd, 1, timeout_ms);
#endif

    if (r == 0) { return 0; }

    if (r > 0)
    {
        got = recv(sock->fd, (char *)buf, buffer_length, 0);

        if (got >= 0) { return (int)got; }
    }

    err = icom_network_session_socket_error();

    /* nothing after all (see socket_open): the same as a timeout */
    if (r > 0 && icom_network_session_error_is_transient(err)) { return 0; }

    icom_network_session_note_error(sock, "receive", err);

    if (!icom_network_session_error_is_transient(err))
    {
        struct timespec ts;

        ts.tv_sec = 0;
        ts.tv_nsec = ICOM_NETWORK_SESSION_RECV_ERROR_PAUSE_MS * 1000000L;
        nanosleep(&ts, NULL);
    }

    return -RIG_EIO;
}

/* Build only the 16-byte header into packet and send (control opcodes/idle).
 * The caller holds s->lock. */
static int icom_network_session_send_control_locked(
    struct icom_network_session_socket *s, uint16_t control, uint16_t sequence)
{
    uint8_t packet[ICOM_NETWORK_HEADER_LEN];

    icom_network_packet_build_control(packet, sizeof(packet), control, sequence,
                                      s->local_id, s->remote_id);
    return icom_network_session_send_raw(s, packet, sizeof(packet));
}

static int icom_network_session_send_control(struct icom_network_session_socket
        *s, uint16_t control)
{
    int ret;

    /* Untracked control/idle packets use sequence 0; only tracked data packets
     * advance send_sequence, which the radio gap-tracks for retransmission. */
    pthread_mutex_lock(&s->lock);
    ret = icom_network_session_send_control_locked(s, control, 0);
    pthread_mutex_unlock(&s->lock);

    return ret;
}

/* defined below; used by icom_network_session_await to keep the link
 * alive during the handshake */
static void icom_network_session_handle_ping(struct icom_network_session_socket
        *s, uint8_t *buf, int length);
static void icom_network_session_handle_retransmit_request(
    struct icom_network_session_socket *s,
    const uint8_t *buf,
    int length);
static void icom_network_session_mark_lost(struct icom_network_session *s,
        unsigned reason);
static int icom_network_session_rx_common(struct icom_network_session *s,
        struct icom_network_session_socket *sock,
        uint8_t *buf, int n,
        enum icom_network_packet_kind *kind);
static void *icom_network_session_reconnect_thread(void *arg);
static void icom_network_session_teardown(struct icom_network_session *s);
static int icom_network_session_connect_locked(struct icom_network_session *s);
static void icom_network_session_request_retransmits(struct
        icom_network_session_socket *sock, int64_t now);

/* Note the sequence number of a tracked packet from the radio (a data packet,
 * which includes its idles and every handshake reply), so that one lost on the
 * way is noticed by the gap the next leaves and can be asked for again.
 * Resending our own request cannot recover a lost reply: the radio has
 * already received that sequence and does not answer it twice.
 *
 * Every tracked packet has to be noted, not only the ones the caller wants:
 * the radio numbers its idles in the same sequence as its CI-V frames and
 * replies, so skipping them would leave a false gap for each, and those gaps
 * would be asked for over and over.
 *
 * Returns ICOM_NETWORK_RX_DUPLICATE for a packet already received or addressed
 * to another client, which the caller discards. Packets that are not tracked
 * are always new. */
static enum icom_network_rx_result icom_network_session_track_rx(
    struct icom_network_session_socket *sock, const uint8_t *buf, int n)
{
    struct icom_network_rxtrack *rt = &sock->rxtrack;
    enum icom_network_rx_result result;
    uint16_t type, sequence;

    if (n < ICOM_NETWORK_HEADER_LEN) { return ICOM_NETWORK_RX_NEW; }

    type = icom_network_get_le16(buf + ICOM_NETWORK_OFF_TYPE);
    sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

    if (type != ICOM_NETWORK_PACKET_TYPE_DATA) { return ICOM_NETWORK_RX_NEW; }

    /* Not of this stream: the receiver (0x0c) is another client, whose
     * packets a radio still holding its stream may send here. */
    if (icom_network_get_be32(buf + ICOM_NETWORK_OFF_REMOTE_ID)
            != sock->local_id)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: %s sequence %u for another client "
                  "dropped\n", __func__,
                  icom_network_session_role_name(sock->role),
                  (unsigned)sequence);
        return ICOM_NETWORK_RX_DUPLICATE;
    }

    /* Sequence 0 is the radio's first tracked packet on a stream, but it is
     * also what untracked packets carry. Track it only where the numbering
     * can be at 0 -- the start of a stream, or across a wrap -- and never
     * drop one as a copy. */
    if (sequence == 0 && rt->started
            && rt->last_sequence >= ICOM_NETWORK_MISSING_FLUSH
            && rt->last_sequence <= 0xffff - ICOM_NETWORK_MISSING_FLUSH)
    {
        return ICOM_NETWORK_RX_NEW;
    }

    result = icom_network_rxtrack_observe(rt, sequence, icom_network_now_ms());

    if (sequence == 0 && result == ICOM_NETWORK_RX_DUPLICATE)
    {
        return ICOM_NETWORK_RX_NEW;
    }

    if (result == ICOM_NETWORK_RX_RESYNC)
    {
        /* Too many outstanding gaps, a jump far beyond the replay window, or
         * the radio numbering from scratch: the missing set can no longer be
         * recovered by retransmits, so drop it and start again here rather
         * than asking forever. */
        rig_debug(RIG_DEBUG_WARN, "%s: %s sequence resync at %u\n", __func__,
                  icom_network_session_role_name(sock->role),
                  (unsigned)sequence);
        icom_network_rxtrack_reset(rt);
        icom_network_rxtrack_observe(rt, sequence, icom_network_now_ms());
        sock->resyncs++;
    }
    else if (result == ICOM_NETWORK_RX_DUPLICATE)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: %s duplicate of sequence %u dropped\n",
                  __func__, icom_network_session_role_name(sock->role),
                  (unsigned)sequence);
    }

    return result;
}

/* A disconnect has asked the reconnect thread to stop: give up on the
 * handshake instead of waiting out its timeouts. An application's own connect
 * clears the request before it starts, so it is never cut short. */
static int icom_network_session_aborting(
    const struct icom_network_session_socket *sock)
{
    return sock->session != NULL && sock->session->stop_reconnect;
}

/*
 * Read packets on socket s until one matches, within timeout_ms. want_ctl >= 0
 * demands that exact control opcode; want_ctl < 0 matches on want_kind alone.
 * The radio interleaves idle, probe and ping traffic during the handshake, so
 * anything that does not match is discarded rather than mistaken for the reply
 * (pings and retransmit requests are still serviced, since the radio will not
 * advance the handshake otherwise).
 * Returns the matching packet length, or 0 on timeout.
 */
static int icom_network_session_await(struct icom_network_session_socket *s,
                                      uint8_t *rbuf,
                                      size_t recv_buffer_length,
                                      enum icom_network_packet_kind want_kind, int want_ctl,
                                      int timeout_ms)
{
    int64_t deadline = icom_network_now_ms() + timeout_ms;
    int64_t last_idle = 0;

    while (icom_network_now_ms() < deadline
            && !icom_network_session_aborting(s))
    {
        enum icom_network_packet_kind k;
        int n;

        /* keep a steady idle stream going so the radio treats the link as
         * established and will answer login, token, connection_info, etc. */
        if (icom_network_now_ms() - last_idle >= ICOM_NETWORK_SESSION_IDLE_MS)
        {
            (void)icom_network_session_send_control(s, ICOM_NETWORK_CTL_IDLE);
            last_idle = icom_network_now_ms();
        }

        /* Ask again for any reply the radio sent that never arrived. */
        icom_network_session_request_retransmits(s, icom_network_now_ms());

        n = icom_network_session_recv_timeout(s, rbuf, recv_buffer_length, 50);

        if (n <= 0) { continue; }

        if (s->remote_id == 0)
        {
            struct icom_network_packet_header h;

            if (icom_network_packet_parse_header(rbuf, n, &h) == RIG_OK)
            {
                s->remote_id = h.local_id;
            }
        }

        /* Keep the link alive: the radio will not advance (e.g. answer login)
         * unless its pings are answered during the handshake. That is the same
         * servicing the receive threads do, so it is the same function -- with
         * no session yet, hence the NULL. */
        if (icom_network_session_rx_common(NULL, s, rbuf, n, &k))
        {
            continue;
        }

        /* A copy of an earlier reply cannot be the answer to this request. */
        if (icom_network_session_track_rx(s, rbuf, n) == ICOM_NETWORK_RX_DUPLICATE)
        {
            continue;
        }

        if (want_ctl >= 0)
        {
            uint16_t ctl = icom_network_get_le16(rbuf + ICOM_NETWORK_OFF_TYPE);

            if (k == ICOM_NETWORK_PACKET_KIND_CONTROL
                    && ctl == (uint16_t)want_ctl)
            {
                return n;
            }
        }
        else if (k == want_kind)
        {
            return n;
        }

        /* idle / ping / unrelated handshake noise — keep reading */
    }

    return 0;
}

/* Send a handshake opcode and wait for the specific reply it earns, resending
 * the request if that reply does not arrive in time. Anything else that shows
 * up meanwhile is discarded rather than accepted, so an unrelated control
 * frame cannot stand in for the answer we need. */
static int icom_network_session_exchange(struct icom_network_session_socket *s,
        uint16_t control, uint16_t expect_control,
        uint8_t *rbuf, size_t recv_buffer_length, int *response_length)
{
    int tries;

    for (tries = 0; tries < ICOM_NETWORK_SESSION_HANDSHAKE_TRIES
            && !icom_network_session_aborting(s); tries++)
    {
        int n;
        (void)icom_network_session_send_control(s, control);
        n = icom_network_session_await(s, rbuf, recv_buffer_length,
                                       ICOM_NETWORK_PACKET_KIND_CONTROL,
                                       (int)expect_control,
                                       ICOM_NETWORK_SESSION_HANDSHAKE_TIMEOUT_MS);

        if (n > 0)
        {
            if (response_length) { *response_length = n; }

            return RIG_OK;
        }
    }

    return -RIG_ETIMEOUT;
}

/* Send a data packet, await a reply of the expected kind. */
static int icom_network_session_send_recv(struct icom_network_session_socket *s,
        const uint8_t *packet,
        size_t length,
        enum icom_network_packet_kind want,
        uint8_t *rbuf, size_t recv_buffer_length, int *response_length)
{
    int tries;

    for (tries = 0; tries < ICOM_NETWORK_SESSION_HANDSHAKE_TRIES
            && !icom_network_session_aborting(s); tries++)
    {
        int n;
        (void)icom_network_session_send_tracked(s, packet, length, 1);
        n = icom_network_session_await(s, rbuf, recv_buffer_length, want, -1,
                                       ICOM_NETWORK_SESSION_HANDSHAKE_TIMEOUT_MS);

        if (n > 0)
        {
            if (response_length) { *response_length = n; }

            return RIG_OK;
        }
    }

    return -RIG_ETIMEOUT;
}

/* ------------------------------------------------------------------ */
/* CI-V receive queue                                                  */
/* ------------------------------------------------------------------ */

static void icom_network_session_civ_rx_push(struct icom_network_session *s,
        const uint8_t *frame, size_t length)
{
    if (length > ICOM_NETWORK_SESSION_CIV_FRAME_MAX)
    {
        length = ICOM_NETWORK_SESSION_CIV_FRAME_MAX;
    }

    pthread_mutex_lock(&s->civ_rx_lock);

    if (s->civ_rx_count == ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH)
    {
        /* queue full: drop the oldest frame to keep the freshest */
        s->civ_rx_tail = (s->civ_rx_tail + 1) % ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH;
        s->civ_rx_count--;
    }

    memcpy(s->civ_rx_q[s->civ_rx_head].data, frame, length);
    s->civ_rx_q[s->civ_rx_head].length = length;
    s->civ_rx_head = (s->civ_rx_head + 1) % ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH;
    s->civ_rx_count++;
    pthread_cond_signal(&s->civ_rx_cond);

    pthread_mutex_unlock(&s->civ_rx_lock);
}

/* ------------------------------------------------------------------ */
/* handle an incoming packet on a socket (shared by both threads)      */
/* ------------------------------------------------------------------ */

/* Caller holds audio.lock. A new epoch owns neither old packets nor retries. */
static void icom_network_audio_invalidate_locked(struct icom_network_session *s)
{
    icom_network_txbuf_init(&s->audio.txbuf);
    s->audio_tx_pending = 0;
    s->audio_tx_epoch++;
}

/* Answer a request for the sequences [first, last], modulo 2^16. The stored
 * packets among them are replayed. Those before the oldest of these were sent
 * and dropped since (purged or overwritten): each gets an idle of its
 * sequence, as wfview sends, because the radio holds back what came after a
 * missing sequence until it has it, for as long as the stream lasts. */
static void icom_network_session_answer_retransmit(
    struct icom_network_session_socket *s, uint16_t first, uint16_t last)
{
    size_t cursor = 0, packet_length;
    const uint8_t *p;
    uint16_t sequence, end;
    int replayed = 0, dropped = 0;

    pthread_mutex_lock(&s->lock);

    if (s->role == ICOM_NETWORK_ROLE_AUDIO
            && (s->session->lost || s->session->stop_reconnect))
    {
        icom_network_audio_invalidate_locked(s->session);
    }

    p = icom_network_txbuf_next_in_range(&s->txbuf, first, last, &cursor,
                                         &packet_length);
    /* the range up to its oldest stored packet, or all of it */
    end = p ? icom_network_get_le16(p + ICOM_NETWORK_OFF_SEQUENCE)
          : (uint16_t)(last + 1);

    /* stopping at the next sequence to send: none from there on was sent */
    for (sequence = first; sequence != end
            && (int16_t)(s->send_sequence - sequence) > 0;
            sequence = (uint16_t)(sequence + 1))
    {
        /* IDLE would tell the radio to skip audio we can still submit. */
        if (s->role == ICOM_NETWORK_ROLE_AUDIO && s->session->audio_tx_pending
                && sequence == s->session->audio_pending_sequence)
        {
            continue;
        }

        (void)icom_network_session_send_control_locked(s, ICOM_NETWORK_CTL_IDLE,
                sequence);
        dropped++;
    }

    for (; p != NULL; p = icom_network_txbuf_next_in_range(&s->txbuf, first,
            last, &cursor, &packet_length))
    {
        (void)icom_network_session_send_raw(s, p, packet_length);
        replayed++;
    }

    pthread_mutex_unlock(&s->lock);
    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: rig requests retransmit sequences=%u-%u (%d replayed, %d no "
              "longer held)\n", __func__, first, last, replayed, dropped);
}

/* Reply to a retransmit request by replaying stored packets. */
static void icom_network_session_handle_retransmit_request(
    struct icom_network_session_socket *s,
    const uint8_t *buf,
    int length)
{
    size_t i;
    size_t n = (length > ICOM_NETWORK_HEADER_LEN)
               ? (size_t)(length - ICOM_NETWORK_HEADER_LEN) / 4 : 0;

    if (n == 0)
    {
        /* single-sequence form: sequence is in the header */
        uint16_t sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        icom_network_session_answer_retransmit(s, sequence, sequence);
        return;
    }

    for (i = 0; i < n; i++)
    {
        /* Each entry is a range [first, last]; a radio asks for a run of lost
         * packets in one (the IC-7760 and IC-9700 do), so replay all of it. */
        const uint8_t *entry = buf + ICOM_NETWORK_HEADER_LEN + i * 4;

        icom_network_session_answer_retransmit(s, icom_network_get_le16(entry),
                                               icom_network_get_le16(entry + 2));
    }
}

/* Reply to a ping request by echoing it with reply=0x01. */
static void icom_network_session_handle_ping(struct icom_network_session_socket
        *s, uint8_t *buf, int length)
{
    if (length < 0x15) { return; }

    if (buf[0x10] == 0x00) /* request -> respond */
    {
        buf[0x10] = 0x01;
        /* swap local_id/remote_id so it routes back */
        icom_network_put_be32(buf + ICOM_NETWORK_OFF_LOCAL_ID, s->local_id);
        icom_network_put_be32(buf + ICOM_NETWORK_OFF_REMOTE_ID, s->remote_id);
        (void)icom_network_session_send_raw(s, buf, (size_t)length);
    }
}

/* ------------------------------------------------------------------ */
/* receive threads                                                     */
/* ------------------------------------------------------------------ */

/* The part of the receive loop all three sockets share: anything arriving at
 * all is proof the radio is alive, and pings and retransmit requests are
 * answered the same way whichever socket they came in on. Returns non-zero
 * when the packet was one of those and has been dealt with, leaving each
 * thread to handle only the kind that is its own.
 *
 * *kind is set for the caller either way, so classification happens once.
 * buf is not const: a ping request is turned into its reply in place.
 *
 * s may be NULL, which is how the handshake uses it: icom_network_session_await
 * runs before the session has threads, but the radio still will not advance
 * unless its pings are answered. */
static int icom_network_session_rx_common(struct icom_network_session *s,
        struct icom_network_session_socket *sock,
        uint8_t *buf, int n,
        enum icom_network_packet_kind *kind)
{
    (void)s;

    *kind = icom_network_packet_classify(buf, n, sock->role);

    /* Anything from the radio proves the socket alive, except a ping on the
     * CI-V socket: a radio that has given up the CI-V stream still answers
     * those (IC-7760, IC-9700), and it sends idles while it serves it. */
    if (sock->role != ICOM_NETWORK_ROLE_CIV
            || *kind != ICOM_NETWORK_PACKET_KIND_PING)
    {
        sock->last_heard_ms = icom_network_now_ms();
    }

    sock->error_since_ms = 0;

    switch (*kind)
    {
    case ICOM_NETWORK_PACKET_KIND_PING:
        icom_network_session_handle_ping(sock, buf, n);
        return 1;

    case ICOM_NETWORK_PACKET_KIND_RETRANSMIT:
        icom_network_session_handle_retransmit_request(sock, buf, n);
        return 1;

    default:
        return 0;
    }
}


/* Unsolicited status: the radio is ending the session, most often because
 * another client has taken it. The solicited one is consumed by the handshake
 * before the control thread runs. */
static void icom_network_session_handle_status(struct icom_network_session *s,
        const uint8_t *buf, int n)
{
    struct icom_network_packet_status status;

    int parsed = icom_network_packet_parse_status(buf, n, &status);

    if (parsed == RIG_OK && status.disconnect)
    {
        icom_network_session_mark_lost(s, RIG_COMM_REASON_PEER_DISCONNECT);
    }
}

/* Declare the session lost when one of its sockets has received nothing for
 * the liveness timeout. Each socket is checked on its own, because traffic on
 * one says nothing about another: the control socket can go on exchanging
 * keepalives while the radio has stopped serving the CI-V port. The audio
 * socket counts only while its stream runs. The radio sends every socket
 * steady traffic (measured on an IC-7610 and IC-9700: about 23 packets a
 * second on control, 46 on CI-V, 115 on audio while streaming), so silence is
 * real.
 *
 * A socket error alone never ends the session: a network path that fails for
 * a moment (an interface going down and up, a roam) must be ridden out as
 * long as the user's timeout allows, and a timeout of 0 means never give up.
 * It only names the cause: silence with a hard error since the last packet is
 * reported as SOCKET_ERROR rather than LINK_TIMEOUT. */
static void icom_network_session_check_health(struct icom_network_session *s,
        int64_t now)
{
    struct icom_network_session_socket *sockets[3];
    struct icom_network_session_socket *lost = NULL;
    int i, count = 0;

    if (s->lost) { return; }

    sockets[count++] = &s->control;
    sockets[count++] = &s->civ;

    if (s->audio_active) { sockets[count++] = &s->audio; }

    if (s->config.liveness_timeout_ms <= 0) { return; }

    /* Several sockets can pass the timeout in the same sweep -- they usually
     * go quiet together. Report the one that also reports errors, since a
     * socket error says more about why than plain silence does, and the
     * answer should not depend on the order they are checked in. */
    for (i = 0; i < count; i++)
    {
        struct icom_network_session_socket *sock = sockets[i];
        int failing;

        if (now - sock->last_heard_ms <= s->config.liveness_timeout_ms)
        {
            continue;
        }

        failing = icom_network_session_socket_failing(sock);

        if (lost == NULL || failing) { lost = sock; }

        if (failing) { break; }
    }

    if (lost != NULL)
    {
        int failing = icom_network_session_socket_failing(lost);

        rig_debug(RIG_DEBUG_ERR,
                  "%s: nothing received on the %s socket for %lld ms%s\n",
                  __func__, icom_network_session_role_name(lost->role),
                  (long long)(now - lost->last_heard_ms),
                  failing ? ", and it reports errors" : "");
        icom_network_session_mark_lost(s, failing
                                       ? RIG_COMM_REASON_SOCKET_ERROR
                                       : RIG_COMM_REASON_LINK_TIMEOUT);
    }
}

static void *icom_network_session_control_thread(void *arg)
{
    struct icom_network_session *s = arg;
    int64_t last_idle = 0, last_ping = 0,
            last_token = icom_network_now_ms();
    uint8_t buf[ICOM_NETWORK_SESSION_PACKET_MAX];

    while (!s->stop)
    {
        int64_t now;
        int n = icom_network_session_recv_timeout(&s->control, buf, sizeof(buf), 50);

        if (n > 0)
        {
            enum icom_network_packet_kind k;

            int handled = icom_network_session_rx_common(s, &s->control, buf, n,
                          &k);

            if (!handled
                    && icom_network_session_track_rx(&s->control, buf, n)
                    != ICOM_NETWORK_RX_DUPLICATE
                    && k == ICOM_NETWORK_PACKET_KIND_STATUS)
            {
                icom_network_session_handle_status(s, buf, n);
            }
        }

        now = icom_network_now_ms();
        /* A lost status packet (the radio ending the session) is worth
         * asking for again, as on the CI-V socket. */
        icom_network_session_request_retransmits(&s->control, now);

        icom_network_session_check_health(s, now);

        if (now - last_idle >= ICOM_NETWORK_SESSION_IDLE_MS)
        {
            (void)icom_network_session_send_control(&s->control, ICOM_NETWORK_CTL_IDLE);
            last_idle = now;
        }

        if (now - last_ping >= ICOM_NETWORK_SESSION_PING_MS)
        {
            uint8_t packet[0x15];
            uint16_t sequence;
            pthread_mutex_lock(&s->control.lock);
            sequence = s->control.untracked_sequence++; /* ping is untracked */
            pthread_mutex_unlock(&s->control.lock);
            (void)icom_network_packet_build_ping(packet, sizeof(packet), 0x00,
                                           (uint32_t)now, sequence,
                                           s->control.local_id,
                                           s->control.remote_id);
            (void)icom_network_session_send_tracked(&s->control, packet, sizeof(packet), 0);
            last_ping = now;
        }

        if (now - last_token >= ICOM_NETWORK_SESSION_TOKEN_RENEW_MS)
        {
            (void)icom_network_session_send_token(s, ICOM_NETWORK_TOKEN_RENEW,
                                                  s->radio_identity);
            last_token = now;
        }
    }

    return NULL;
}

/* Issue retransmit requests for any sequences now due on a socket. */
static void icom_network_session_request_retransmits(struct
        icom_network_session_socket *sock, int64_t now)
{
    uint16_t sequences[ICOM_NETWORK_SEQBUF_MAX];
    size_t n;

    n = icom_network_rxtrack_due(&sock->rxtrack, now,
                                 ICOM_NETWORK_SESSION_RETRANSMIT_MS,
                                 sequences, sizeof(sequences) / sizeof(sequences[0]));

    if (n > 0)
    {
        uint8_t packet[ICOM_NETWORK_HEADER_LEN + ICOM_NETWORK_SEQBUF_MAX * 4];
        int length = icom_network_packet_build_retransmit(packet, sizeof(packet),
                     sequences,
                     n, sock->local_id, sock->remote_id);

        if (length > 0)
        {
            (void)icom_network_session_send_raw(sock, packet, (size_t)length);
        }
    }
}

/* One CI-V data packet: recover the frame and decide who receives it. */
static void icom_network_session_civ_handle_frame(struct icom_network_session *s,
        const uint8_t *buf, int n)
{
    struct icom_network_packet_civ civ;
    uint8_t frame[ICOM_NETWORK_SESSION_CIV_FRAME_MAX];
    size_t frame_length;
    int is_echo, consumed = 0;

    if (icom_network_packet_parse_civ(buf, n, &civ) != RIG_OK)
    {
        return;
    }

    frame_length = civ.payload_length;

    if (frame_length > sizeof(frame)) { frame_length = sizeof(frame); }

    memcpy(frame, civ.data, frame_length);

    /* The radio sometimes drops the second 0xFE preamble byte; restore it so
     * the address check below is reliable. */
    if (frame_length >= 2 && frame[0] == 0xfe && frame[1] != 0xfe
            && frame_length < sizeof(frame))
    {
        memmove(frame + 1, frame, frame_length);
        frame[0] = 0xfe;
        frame_length++;
    }

    /* The radio echoes our own commands back, addressed to the radio
     * (FE FE <radio> <controller> ...); drop them so only responses and
     * unsolicited frames reach the transaction layer. */
    is_echo = frame_length >= 3 && frame[2] == s->radio_civ_addr;

    if (is_echo) { return; }

    /* Let the backend route async (spectrum) frames; anything it does not
     * consume is a response, queued for civ_recv. */
    if (s->async_cb)
    {
        consumed = s->async_cb(s->async_ctx, frame, frame_length);
    }

    if (!consumed)
    {
        icom_network_session_civ_rx_push(s, frame, frame_length);
    }
}

static void *icom_network_session_civ_thread(void *arg)
{
    struct icom_network_session *s = arg;
    int64_t last_idle = 0, last_ping = 0;
    uint8_t buf[ICOM_NETWORK_SESSION_PACKET_MAX];

    while (!s->stop)
    {
        int64_t now;
        int n = icom_network_session_recv_timeout(&s->civ, buf, sizeof(buf), 50);

        if (n > 0)
        {
            enum icom_network_packet_kind k;

            int handled = icom_network_session_rx_common(s, &s->civ, buf, n, &k);

            /* A second copy of a frame -- the original arriving after the
             * resend we asked for, say -- must not be delivered twice: a
             * repeated ACK or reply would be taken as the answer to the next
             * command. */
            if (!handled
                    && icom_network_session_track_rx(&s->civ, buf, n)
                    != ICOM_NETWORK_RX_DUPLICATE
                    && k == ICOM_NETWORK_PACKET_KIND_CIV)
            {
                icom_network_session_civ_handle_frame(s, buf, n);
            }
        }

        now = icom_network_now_ms();
        icom_network_session_request_retransmits(&s->civ, now);

        if (now - last_idle >= ICOM_NETWORK_SESSION_IDLE_MS)
        {
            (void)icom_network_session_send_control(&s->civ, ICOM_NETWORK_CTL_IDLE);
            last_idle = now;
        }

        /* The radio needs periodic pings on the CI-V stream too (the same as
         * the control and audio streams); without them it treats the stream as
         * unsynced and intermittently stops answering CI-V commands. */
        if (now - last_ping >= ICOM_NETWORK_SESSION_PING_MS)
        {
            uint8_t packet[0x15];
            uint16_t sequence;
            pthread_mutex_lock(&s->civ.lock);
            sequence = s->civ.untracked_sequence++;
            pthread_mutex_unlock(&s->civ.lock);
            (void)icom_network_packet_build_ping(packet, sizeof(packet), 0x00, (uint32_t)now,
                                           sequence, s->civ.local_id,
                                           s->civ.remote_id);
            (void)icom_network_session_send_tracked(&s->civ, packet, sizeof(packet), 0);
            last_ping = now;
        }

        pthread_mutex_lock(&s->civ.lock);
        icom_network_txbuf_purge(&s->civ.txbuf, now, ICOM_NETWORK_SESSION_PURGE_MS);
        pthread_mutex_unlock(&s->civ.lock);
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* audio receive queue + thread                                        */
/* ------------------------------------------------------------------ */

static void icom_network_session_audio_rx_push(struct icom_network_session *s,
        const uint8_t *data, size_t length,
        const struct icom_network_audio_loss *loss)
{
    if (length > ICOM_NETWORK_SESSION_AUDIO_FRAME_MAX)
    {
        length = ICOM_NETWORK_SESSION_AUDIO_FRAME_MAX;
    }

    pthread_mutex_lock(&s->audio_rx_lock);

    if (s->audio_rx_count == ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH)
    {
        /* Drop the oldest frame to keep the freshest audio, but never
         * silently: its bytes, and whatever was lost before it, become part
         * of the loss reported with the frame the reader gets next. */
        const struct icom_network_audio_loss *old =
                &s->audio_rx_q[s->audio_rx_tail].loss;
        size_t old_length = s->audio_rx_q[s->audio_rx_tail].length;
        struct icom_network_audio_loss *next;

        s->audio_rx_tail = (s->audio_rx_tail + 1) %
                           ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH;
        s->audio_rx_count--;

        next = &s->audio_rx_q[s->audio_rx_tail].loss;
        next->overrun_bytes += (uint32_t)old_length + old->overrun_bytes;
        next->lost_packets += old->lost_packets;
        next->lost_bytes += old->lost_bytes;
        next->lost_unsized |= old->lost_unsized;
    }

    memcpy(s->audio_rx_q[s->audio_rx_head].data, data, length);
    s->audio_rx_q[s->audio_rx_head].length = length;
    s->audio_rx_q[s->audio_rx_head].loss = *loss;
    s->audio_rx_head = (s->audio_rx_head + 1) %
                       ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH;
    s->audio_rx_count++;
    pthread_cond_signal(&s->audio_rx_cond);

    pthread_mutex_unlock(&s->audio_rx_lock);
}

/* Estimated wire size of `count` lost packets starting at `sequence`: the
 * last size seen at each one's position within the frame, else the average of
 * the positions seen so far, else 0 (unknown). */
static uint32_t icom_network_session_audio_lost_bytes(
    const struct icom_network_session *s, uint32_t sequence, uint32_t count)
{
    uint32_t known = 0, known_bytes = 0, total = 0, unknown = 0, i;

    for (i = 0; i < s->audio_phase_count; i++)
    {
        if (s->audio_phase_bytes[i] > 0)
        {
            known++;
            known_bytes += s->audio_phase_bytes[i];
        }
    }

    if (known == 0)
    {
        return 0;
    }

    for (i = 0; i < count; i++)
    {
        uint16_t bytes = s->audio_phase_bytes[((uint16_t)(sequence + i))
                                              % s->audio_phase_count];

        if (bytes > 0) { total += bytes; }
        else { unknown++; }
    }

    return total + unknown * (known_bytes / known);
}

/* Move everything the reorder window has ready onto the audio queue, in
 * sequence order, with each released gap attached to the payload after it. */
static void icom_network_session_audio_release(struct icom_network_session *s,
        int64_t now)
{
    struct stream_reorder_item item;
    int kind;

    while ((kind = stream_reorder_pop(s->audio_reorder, now, &item))
            != STREAM_REORDER_NONE)
    {
        if (kind == STREAM_REORDER_GAP)
        {
            if (item.unsized)
            {
                s->audio_pending_loss.lost_unsized = 1;
            }
            else
            {
                s->audio_pending_loss.lost_packets += item.lost;
                s->audio_pending_loss.lost_bytes +=
                    icom_network_session_audio_lost_bytes(s, item.seq,
                        item.lost);
            }

            continue;
        }

        icom_network_session_audio_rx_push(s, item.data, item.length,
                                           &s->audio_pending_loss);
        memset(&s->audio_pending_loss, 0, sizeof(s->audio_pending_loss));
    }

    pthread_mutex_lock(&s->audio_rx_lock);
    stream_reorder_get_stats(s->audio_reorder, &s->audio_reorder_stats);
    pthread_mutex_unlock(&s->audio_rx_lock);
}

/* One audio data packet: let the reorder window place it, learn its size for
 * sizing later losses, and release whatever is now in order. */
static void icom_network_session_audio_handle_frame(struct icom_network_session *s,
        const uint8_t *buf, int n)
{
    struct icom_network_packet_audio au;
    uint16_t sequence;
    int64_t now = icom_network_now_ms();
    int result;

    if (icom_network_packet_parse_audio(buf, n, &au) != RIG_OK)
    {
        return;
    }

    sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);
    result = stream_reorder_push(s->audio_reorder, sequence, au.data,
                                 au.payload_length, now);

    if (result == STREAM_REORDER_ACCEPTED || result == STREAM_REORDER_RESYNC)
    {
        s->audio_phase_bytes[sequence % s->audio_phase_count] =
            (uint16_t)au.payload_length;
    }

    if (result == STREAM_REORDER_RESYNC)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: audio sequence resync at %u\n", __func__,
                  (unsigned)sequence);
    }
    else if (result == STREAM_REORDER_LATE)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: late audio packet %u dropped\n",
                  __func__, (unsigned)sequence);
    }

    icom_network_session_audio_release(s, now);
}

/* How long to wait before asking for a missing audio packet again. */
static int64_t icom_network_session_audio_retransmit_period(
    const struct icom_network_session *s)
{
    int64_t period = (int64_t)stream_reorder_window_ms(s->audio_reorder) / 2;

    if (period < ICOM_NETWORK_SESSION_AUDIO_RETRANSMIT_MIN_MS)
    {
        period = ICOM_NETWORK_SESSION_AUDIO_RETRANSMIT_MIN_MS;
    }

    if (period > ICOM_NETWORK_SESSION_RETRANSMIT_MS)
    {
        period = ICOM_NETWORK_SESSION_RETRANSMIT_MS;
    }

    return period;
}

/* How long the audio receive loop may block: until a held packet's deadline
 * or a retransmit request falls due, whichever comes first, and never longer
 * than the idle poll interval. A retry falling due sooner than that interval
 * -- any window below about twice it -- is only sent on time because of this;
 * without it the loop would sleep past the request and give up on the packet
 * when the window closed. */
int icom_network_session_audio_wait_ms(const struct stream_reorder *r,
                                       int64_t now_ms, int64_t period_ms)
{
    int64_t due = stream_reorder_next_deadline(r, now_ms);
    int64_t retry = stream_reorder_next_request(r, now_ms, period_ms);

    if (retry >= 0 && (due < 0 || retry < due))
    {
        due = retry;
    }

    if (due >= 0 && due < ICOM_NETWORK_SESSION_AUDIO_POLL_MS)
    {
        return (int)due;
    }

    return ICOM_NETWORK_SESSION_AUDIO_POLL_MS;
}


/* Ask for the audio packets still missing inside the reorder window, again
 * every half window while it lasts. With a zero window nothing is ever asked
 * for: a resend could only arrive behind audio already delivered. */
static void icom_network_session_request_audio_retransmits(
    struct icom_network_session *s, int64_t now)
{
    uint32_t missing[64];
    uint16_t sequences[64];
    uint8_t packet[ICOM_NETWORK_HEADER_LEN + 64 * 4];
    size_t n, i;
    int length;

    n = stream_reorder_missing(s->audio_reorder, now,
                               icom_network_session_audio_retransmit_period(s),
                               missing, sizeof(missing) / sizeof(missing[0]));

    if (n == 0) { return; }

    for (i = 0; i < n; i++)
    {
        sequences[i] = (uint16_t)missing[i];
    }

    length = icom_network_packet_build_retransmit(packet, sizeof(packet),
             sequences, n, s->audio.local_id, s->audio.remote_id);

    if (length > 0)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: requesting %zu audio packet(s) from %u\n",
                  __func__, n, (unsigned)sequences[0]);
        (void)icom_network_session_send_raw(&s->audio, packet, (size_t)length);
    }
}

static void *icom_network_session_audio_thread(void *arg)
{
    struct icom_network_session *s = arg;
    int64_t last_ping = 0;
    uint8_t buf[ICOM_NETWORK_SESSION_PACKET_MAX];

    while (!s->stop && s->audio_active)
    {
        int64_t now = icom_network_now_ms();
        /* Wake for a held packet's deadline, and for a retransmit request
         * falling due, even when nothing arrives. */
        int wait = icom_network_session_audio_wait_ms(s->audio_reorder, now,
                   icom_network_session_audio_retransmit_period(s));
        int n = icom_network_session_recv_timeout(&s->audio, buf, sizeof(buf),
                wait);

        if (n > 0)
        {
            enum icom_network_packet_kind k;

            int handled = icom_network_session_rx_common(s, &s->audio, buf, n,
                          &k);

            if (!handled && k == ICOM_NETWORK_PACKET_KIND_AUDIO)
            {
                icom_network_session_audio_handle_frame(s, buf, n);
            }
        }

        now = icom_network_now_ms();
        icom_network_session_audio_release(s, now);
        icom_network_session_request_audio_retransmits(s, now);

        /* The audio stream keeps alive with pings (not idles); the radio also
         * derives this stream's clock from them and uses it to decide whether
         * incoming TX audio is fresh; without pings it drops all
         * our TX audio. */
        if (now - last_ping >= ICOM_NETWORK_SESSION_AUDIO_PING_MS)
        {
            uint8_t packet[0x15];
            uint16_t sequence;
            pthread_mutex_lock(&s->audio.lock);
            sequence = s->audio.untracked_sequence++;
            pthread_mutex_unlock(&s->audio.lock);
            (void)icom_network_packet_build_ping(packet, sizeof(packet), 0x00,
                                           (uint32_t)now, sequence,
                                           s->audio.local_id,
                                           s->audio.remote_id);
            (void)icom_network_session_send_tracked(&s->audio, packet, sizeof(packet), 0);
            last_ping = now;
        }

        pthread_mutex_lock(&s->audio.lock);
        icom_network_txbuf_purge(&s->audio.txbuf, now, ICOM_NETWORK_SESSION_PURGE_MS);
        pthread_mutex_unlock(&s->audio.lock);
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

struct icom_network_session *
icom_network_session_alloc(const struct icom_network_session_config *config)
{
    struct icom_network_session *s = calloc(1, sizeof(*s));

    if (s == NULL) { return NULL; }

#ifdef __MINGW32__

    /* The session opens its own sockets rather than going through
     * network_open(), so nothing else is guaranteed to have started Winsock
     * in this process. Winsock counts references, so the session holds one
     * of its own for as long as it exists. */
    {
        WSADATA wsadata;

        if (WSAStartup(MAKEWORD(2, 2), &wsadata) != 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: WSAStartup failed (error %d)\n", __func__,
                      WSAGetLastError());
            free(s);
            return NULL;
        }

        s->wsa_started = 1;
    }

#endif

    s->config = *config;
    s->control.fd = -1;
    s->civ.fd = -1;
    s->audio.fd = -1;
    s->control.role = ICOM_NETWORK_ROLE_CONTROL;
    s->civ.role = ICOM_NETWORK_ROLE_CIV;
    s->audio.role = ICOM_NETWORK_ROLE_AUDIO;
    s->control.session = s;
    s->civ.session = s;
    s->audio.session = s;
    /* The socket locks are initialised here rather than in socket_open so that
     * they pair with the destroys in session_free: a connect that fails before
     * a socket is ever opened must not leave an uninitialised mutex to destroy. */
    pthread_mutex_init(&s->control.lock, NULL);
    pthread_mutex_init(&s->civ.lock, NULL);
    pthread_mutex_init(&s->audio.lock, NULL);
    pthread_mutex_init(&s->civ_rx_lock, NULL);
    pthread_cond_init(&s->civ_rx_cond, NULL);
    pthread_mutex_init(&s->audio_rx_lock, NULL);
    pthread_cond_init(&s->audio_rx_cond, NULL);
    pthread_mutex_init(&s->loss_lock, NULL);
    pthread_mutex_init(&s->notify_lock, NULL);
    pthread_mutex_init(&s->audio_state_lock, NULL);
    pthread_rwlock_init(&s->transport_lock, NULL);

    if (s->config.control_port == 0)
    {
        s->config.control_port = ICOM_NETWORK_PORT_CONTROL;
    }

    s->audio_reorder = stream_reorder_new(s->config.rx_reorder_ms, 16,
                                          ICOM_NETWORK_SESSION_AUDIO_REORDER_SLOTS,
                                          ICOM_NETWORK_SESSION_AUDIO_MAX_GAP,
                                          ICOM_NETWORK_SESSION_AUDIO_FRAME_MAX);

    if (s->audio_reorder == NULL)
    {
        icom_network_session_free(s);
        return NULL;
    }

    s->audio_phase_count = 1;

    return s;
}

void icom_network_session_set_async_cb(struct icom_network_session *s,
                                       icom_network_async_cb cb, void *ctx)
{
    s->async_cb = cb;
    s->async_ctx = ctx;
}

void icom_network_session_set_lost_cb(struct icom_network_session *s,
                                      icom_network_lost_cb cb, void *ctx)
{
    s->lost_cb = cb;
    s->lost_ctx = ctx;
}

const struct icom_network_session_config *
icom_network_session_config(const struct icom_network_session *s)
{
    return &s->config;
}

/* Once a newer loss is known, a delayed recovery must not overwrite it. */
static void icom_network_session_notify(struct icom_network_session *s,
                                        unsigned reason)
{
    pthread_mutex_lock(&s->notify_lock);

    if (s->lost_cb && s->loss_reason == reason)
    {
        s->lost_cb(s->lost_ctx, reason);
    }

    pthread_mutex_unlock(&s->notify_lock);
}

/* Record that the session has stopped working. First reason wins: the cause
 * that got here first is the one that actually broke it. */
static void icom_network_session_mark_lost(struct icom_network_session *s,
        unsigned reason)
{
    pthread_mutex_lock(&s->loss_lock);

    if (!s->connected || s->lost)
    {
        pthread_mutex_unlock(&s->loss_lock);
        return;
    }

    /* reason first, so a reader that sees lost also sees why */
    s->loss_reason = reason;
    s->lost = 1;
    pthread_mutex_unlock(&s->loss_lock);

    /* Drop retained TX audio immediately so a lost session cannot keep
     * replaying prior TX packets while the caller tears down. */
    pthread_mutex_lock(&s->audio.lock);
    icom_network_audio_invalidate_locked(s);
    pthread_mutex_unlock(&s->audio.lock);

    rig_debug(RIG_DEBUG_ERR, "%s: session lost (%s)\n", __func__,
              rig_strcommreason(reason));

    icom_network_session_notify(s, reason);
}

unsigned icom_network_session_loss_reason(const struct icom_network_session *s)
{
    return s->loss_reason;
}

int icom_network_session_is_valid(struct icom_network_session *s)
{
    int valid;

    if (s == NULL) { return 0; }

    pthread_mutex_lock(&s->loss_lock);
    valid = s->connected && !s->lost;
    pthread_mutex_unlock(&s->loss_lock);
    return valid;
}

unsigned icom_network_session_generation(const struct icom_network_session *s)
{
    return s->generation;
}

int icom_network_session_is_current(struct icom_network_session *s,
                                    unsigned generation, unsigned *reason)
{
    int current;

    pthread_mutex_lock(&s->loss_lock);
    current = s->generation == generation && s->connected && !s->lost;

    /* Still that connection: its own reason. Replaced since: the reason the
     * connection before the current one ended. */
    if (!current && reason)
    {
        *reason = s->generation == generation ? s->loss_reason
                  : s->previous_loss_reason;
    }

    pthread_mutex_unlock(&s->loss_lock);
    return current;
}

void icom_network_session_resync_counts(const struct icom_network_session *s,
                                        unsigned *civ, unsigned *audio)
{
    if (civ) { *civ = s->civ.resyncs; }

    if (audio)
    {
        pthread_mutex_lock((pthread_mutex_t *)&s->audio_rx_lock);
        *audio = (unsigned)s->audio_reorder_stats.resyncs;
        pthread_mutex_unlock((pthread_mutex_t *)&s->audio_rx_lock);
    }
}

void icom_network_session_audio_stats(const struct icom_network_session *s,
                                      struct stream_reorder_stats *stats)
{
    pthread_mutex_lock((pthread_mutex_t *)&s->audio_rx_lock);
    *stats = s->audio_reorder_stats;
    pthread_mutex_unlock((pthread_mutex_t *)&s->audio_rx_lock);
}

static struct icom_network_session_socket *icom_network_session_socket_for(
    struct icom_network_session *s, enum icom_network_socket_role role)
{
    if (role == ICOM_NETWORK_ROLE_CIV) { return &s->civ; }

    if (role == ICOM_NETWORK_ROLE_AUDIO) { return &s->audio; }

    return &s->control;
}


void icom_network_session_test_fail_socket(struct icom_network_session *s,
        enum icom_network_socket_role role, int err)
{
    struct icom_network_session_socket *sock =
        icom_network_session_socket_for(s, role);

    /* the same path a real failure takes, so the test sees the same filter */
    icom_network_session_note_error(sock, "test injection", err);
}


void icom_network_session_test_fail_next_audio_send(
    struct icom_network_session *s)
{
    pthread_mutex_lock(&s->audio.lock);
    s->fail_next_audio_send = 1;
    pthread_mutex_unlock(&s->audio.lock);
}

void icom_network_session_test_tx_io(struct icom_network_session *s,
                                     const struct icom_network_tx_test_io *io)
{
    pthread_mutex_lock(&s->audio.lock);
    s->tx_test_io = io ? *io : (struct icom_network_tx_test_io) { 0 };
    pthread_mutex_unlock(&s->audio.lock);
}

void icom_network_session_test_age_socket(struct icom_network_session *s,
        enum icom_network_socket_role role, int age_ms)
{
    struct icom_network_session_socket *sock =
        icom_network_session_socket_for(s, role);

    sock->last_heard_ms = icom_network_now_ms() - age_ms;
}

void icom_network_session_test_fail_thread_start(
    struct icom_network_session *s,
    enum icom_network_socket_role role)
{
    if (s == NULL) { return; }

    struct icom_network_session_socket *sock =
        icom_network_session_socket_for(s, role);

    sock->fail_thread_start = 1;
}

void icom_network_session_test_set_before_recovery_cb(
    struct icom_network_session *s,
    icom_network_before_recovery_cb cb, void *ctx)
{
    if (s == NULL) { return; }

    s->before_recovery_cb = cb;
    s->before_recovery_ctx = ctx;
}

int icom_network_session_tx_audio_available(const struct icom_network_session
        *s)
{
    return s->tx_audio_available;
}

/* Decode the capabilities response, pick the radio this session will use, and
 * check the configured sample rate against what that radio advertises.
 *
 * Selection is by net_radio_index when set, else by net_radio_name, else by the
 * model's own name. A radio's built-in server advertises exactly one radio; a
 * PC running RS-BA1 can advertise several, which is what the index and name
 * selectors are for. */
static int icom_network_session_apply_capabilities(
    struct icom_network_session *s, const uint8_t *buf, size_t length)
{
    struct icom_network_packet_capabilities caps;
    const struct icom_network_packet_radio_cap *radio;
    const char *selector;
    char rates[128];
    char identity[32];
    int index;
    int i;

    int parsed = icom_network_packet_parse_capabilities(buf, length, &caps);

    if (parsed != RIG_OK || caps.radio_parsed == 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no usable radio in capabilities response\n",
                  __func__);
        return -RIG_EPROTO;
    }

    if (caps.radio_count > caps.radio_parsed)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: server advertises %u radios, only the first %u are usable\n",
                  __func__, (unsigned)caps.radio_count,
                  (unsigned)caps.radio_parsed);
    }

    for (i = 0; i < (int)caps.radio_parsed; i++)
    {
        char tx_rates[128];
        const char *link;

        /* The link type is worth surfacing: dropouts on a streaming session
         * mean something different over WiFi than over Ethernet. */
        switch (caps.radio[i].connection_type)
        {
        case ICOM_NETWORK_CONNTYPE_WIFI:     link = "wifi";     break;

        case ICOM_NETWORK_CONNTYPE_ETHERNET: link = "ethernet"; break;

        default:                             link = "unknown";  break;
        }

        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: radio %d: name='%s' audio='%s' civ=0x%02x link=%s "
                  "rx_rates=[%s] tx_rates=[%s]\n",
                  __func__, i, caps.radio[i].name, caps.radio[i].audio,
                  caps.radio[i].civ_addr, link,
                  icom_network_rate_list(caps.radio[i].rx_rate, rates,
                                         sizeof(rates)),
                  icom_network_rate_list(caps.radio[i].tx_rate, tx_rates,
                                         sizeof(tx_rates)));
    }

    selector = s->config.radio_select_name[0] ? s->config.radio_select_name
               : s->config.radio_name;
    index = icom_network_select_radio(&caps, s->config.radio_index, selector);

    if (index < 0)
    {
        if (s->config.radio_index >= 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: net_radio_index %d out of range, server "
                      "advertises %u radio(s)\n", __func__,
                      s->config.radio_index, (unsigned)caps.radio_parsed);
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: no advertised radio named '%s'; use net_radio_name or "
                      "net_radio_index to select one\n", __func__, selector);
        }

        /* The precise reason is in the log above; to the caller both are the
         * same thing: the configuration names a radio this server has not
         * offered. */
        return -RIG_ECONF;
    }

    radio = &caps.radio[index];

    if (strcasecmp(radio->name, s->config.radio_name) != 0)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: selected radio is '%s' but this backend is for '%s'; "
                  "commands may not match the radio\n",
                  __func__, radio->name, s->config.radio_name);
    }

    int rx_rate_ok = icom_network_rate_supported(radio->rx_rate,
                     (int)s->config.sample_rate);

    if (!rx_rate_ok)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: radio '%s' does not support %u Hz; advertised rates: %s\n",
                  __func__, radio->name, s->config.sample_rate,
                  icom_network_rate_list(radio->rx_rate, rates, sizeof(rates)));
        return -RIG_ECONF;
    }

    s->tx_audio_available = radio->tx_rate != 0
                            && icom_network_rate_supported(radio->tx_rate,
                                (int)s->config.sample_rate);

    if (s->config.tx_enable && !s->tx_audio_available)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: radio '%s' advertises no TX audio at %u Hz (rates: %s); "
                  "transmit streaming disabled\n",
                  __func__, radio->name, s->config.sample_rate,
                  icom_network_rate_list(radio->tx_rate, rates, sizeof(rates)));
    }

    memcpy(s->radio_identity, radio->identity, sizeof(s->radio_identity));
    SNPRINTF(s->radio_name, sizeof(s->radio_name), "%s", radio->name);
    s->radio_civ_addr = radio->civ_addr;

    if (radio->use_mac)
    {
        SNPRINTF(identity, sizeof(identity), "mac %02x:%02x:%02x:%02x:%02x:%02x",
                 radio->mac_address[0], radio->mac_address[1],
                 radio->mac_address[2], radio->mac_address[3],
                 radio->mac_address[4], radio->mac_address[5]);
    }
    else
    {
        SNPRINTF(identity, sizeof(identity), "guid");
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: selected radio %d '%s' civ=0x%02x %s "
              "baud=%u\n", __func__, index, radio->name, radio->civ_addr,
              identity, radio->baudrate);

    return RIG_OK;
}

/* ------------------------------------------------------------------ */
/* connect() stages                                                    */
/*                                                                      */
/* The handshake is a fixed sequence of exchanges with the radio. Each   */
/* stage is its own function so the order stays readable and any one of  */
/* them can be reasoned about in isolation.                             */
/* ------------------------------------------------------------------ */

/* Open the control socket and complete the discovery exchange the radio
 * requires before it will accept a login. */
static int icom_network_session_stage_control(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    int response_length, ret;

    ret = icom_network_session_socket_open(&s->control, s->config.host,
                                           s->config.control_port);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_exchange(&s->control, ICOM_NETWORK_CTL_PROBE,
                                        ICOM_NETWORK_CTL_PRESENT, rbuf,
                                        sizeof(rbuf), &response_length);

    if (ret != RIG_OK) { return ret; }

    return icom_network_session_exchange(&s->control, ICOM_NETWORK_CTL_READY,
                                         ICOM_NETWORK_CTL_READY, rbuf,
                                         sizeof(rbuf), &response_length);
}

/* Authenticate. On success the session holds the token every later request
 * must carry. */
static int icom_network_session_stage_login(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    struct icom_network_packet_login_response lr;
    int response_length, ret, packet_length;
    uint16_t sequence;

    s->auth_inner_sequence =
        0x30;   /* inner auth sequence starts at 0x30 (the value the radio expects) */
    /* Client-chosen request id, echoed back by the radio in every token
     * response so replies can be matched to requests. Any value works; this
     * one is a fixed arbitrary marker because a session only ever has one
     * token exchange in flight. */
    s->token_request = 0x1234;

    pthread_mutex_lock(&s->control.lock);
    sequence = s->control.send_sequence++;
    pthread_mutex_unlock(&s->control.lock);
    packet_length = icom_network_packet_build_login(packet, sizeof(packet),
                    s->config.username,
                    s->config.password, s->config.client_name,
                    s->auth_inner_sequence++, s->token_request, 0,
                    sequence, s->control.local_id,
                    s->control.remote_id);

    if (packet_length < 0)
    {
        return packet_length;
    }

    ret = icom_network_session_send_recv(&s->control, packet, packet_length,
                                         ICOM_NETWORK_PACKET_KIND_LOGIN_RESPONSE, rbuf,
                                         sizeof(rbuf), &response_length);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no login response\n", __func__);
        return ret;
    }

    int parsed = icom_network_packet_parse_login_response(rbuf, response_length,
                 &lr);

    if (parsed != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed login response\n", __func__);
        return -RIG_EPROTO;
    }

    if (lr.error != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: login rejected, error=0x%08x\n",
                  __func__, (unsigned)lr.error);
        return lr.error == ICOM_NETWORK_LOGIN_ERROR_CREDENTIALS
               ? -RIG_ESECURITY : -RIG_ERJCTED;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: login OK, conn='%s'\n",
              __func__, lr.connection);

    s->token = lr.token;

    return RIG_OK;
}

/* Create the session token; the radio answers with its capability list, from
 * which the radio to use is selected. */
static int icom_network_session_stage_capabilities(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    int response_length, ret, packet_length;
    uint16_t sequence;

    pthread_mutex_lock(&s->control.lock);
    sequence = s->control.send_sequence++;
    pthread_mutex_unlock(&s->control.lock);
    packet_length = icom_network_packet_build_token(packet, sizeof(packet),
                    ICOM_NETWORK_TOKEN_CREATE,
                    s->auth_inner_sequence++, s->token_request,
                    s->token, NULL, sequence,
                    s->control.local_id,
                    s->control.remote_id);

    if (packet_length < 0)
    {
        return packet_length;
    }

    ret = icom_network_session_send_recv(&s->control, packet, packet_length,
                                         ICOM_NETWORK_PACKET_KIND_CAPABILITIES, rbuf,
                                         sizeof(rbuf), &response_length);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no capabilities response\n", __func__);
        return ret;
    }

    return icom_network_session_apply_capabilities(s, rbuf, response_length);
}

/* Create one data socket and record the local port, which connection_info has
 * to report to the radio so it knows where to send. */
static int icom_network_session_stage_open_data_socket(
    struct icom_network_session *s,
    struct icom_network_session_socket *sock, uint16_t *local_port)
{
    struct sockaddr_in sa;
    socklen_t addr_length = sizeof(sa);
    int ret = icom_network_session_socket_open(sock, s->config.host,
              s->config.control_port);

    if (ret != RIG_OK) { return ret; }

    getsockname(sock->fd, (struct sockaddr *)&sa, &addr_length);
    *local_port = ntohs(sa.sin_port);

    return RIG_OK;
}

/* Ask for the streams this session wants and read back the ports the radio
 * assigned to them. */
static int icom_network_session_stage_connection_info(
    struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    struct icom_network_connection_info_request connection_request;
    struct icom_network_packet_status st;
    int response_length, ret, packet_length;
    uint16_t sequence;

    memset(&connection_request, 0, sizeof(connection_request));
    connection_request.inner_sequence = s->auth_inner_sequence++;
    connection_request.token_request = s->token_request;
    connection_request.token = s->token;
    connection_request.identity = s->radio_identity;
    connection_request.name = s->radio_name;
    connection_request.username = s->config.username;
    connection_request.rx_enable = 1;
    connection_request.tx_enable = (s->config.tx_enable
                                    && s->tx_audio_available) ? 1 : 0;
    connection_request.rx_codec = s->config.rx_codec;
    connection_request.tx_codec = s->config.tx_codec;
    connection_request.rx_rate = s->config.sample_rate;
    connection_request.tx_rate = s->config.sample_rate;
    connection_request.civ_port = s->civ_local_port;
    connection_request.audio_port = s->audio_local_port;
    /* TX jitter-buffer length (ms): the radio uses it as the freshness window
     * for incoming TX audio. */
    connection_request.txbuffer_ms = s->config.tx_buffer_ms ?
                                     s->config.tx_buffer_ms :
                                     ICOM_NETWORK_DEFAULT_LATENCY_MS;
    connection_request.convert_audio = 1;

    pthread_mutex_lock(&s->control.lock);
    sequence = s->control.send_sequence++;
    pthread_mutex_unlock(&s->control.lock);
    packet_length = icom_network_packet_build_connection_info(packet,
                    sizeof(packet),
                    &connection_request, sequence,
                    s->control.local_id, s->control.remote_id);

    if (packet_length < 0)
    {
        return packet_length;
    }

    ret = icom_network_session_send_recv(&s->control, packet, packet_length,
                                         ICOM_NETWORK_PACKET_KIND_STATUS, rbuf, sizeof(rbuf),
                                         &response_length);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no status response\n", __func__);
        return ret;
    }

    int parsed = icom_network_packet_parse_status(rbuf, response_length, &st);

    if (parsed != RIG_OK || st.error != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: status error=0x%08x\n", __func__,
                  (unsigned)st.error);
        return -RIG_EPROTO;
    }

    s->civ_server_port = st.civ_port;
    s->audio_server_port = st.audio_port;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: status OK, civ_port=%u audio_port=%u\n",
              __func__, s->civ_server_port, s->audio_server_port);

    return RIG_OK;
}

/* Point a data socket at the port the radio assigned it. */
static int icom_network_session_stage_reconnect_data_socket(
    struct icom_network_session *s,
    struct icom_network_session_socket *sock, uint16_t port)
{
    struct sockaddr_in sa;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, s->config.host, &sa.sin_addr);

    if (connect(sock->fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)
    {
        return -RIG_EIO;
    }

    /* Winsock and systems without per-send nonblocking flags also change
     * recv(). The receive loop already tolerates stale readability. */
#if defined(__MINGW32__) || !defined(MSG_DONTWAIT)
    if (sock->role == ICOM_NETWORK_ROLE_AUDIO)
    {
#ifdef __MINGW32__
        u_long enabled = 1;
        int ret = ioctlsocket(sock->fd, FIONBIO, &enabled);
#else
        int flags = fcntl(sock->fd, F_GETFL, 0);
        int ret = flags < 0 ? -1 : fcntl(sock->fd, F_SETFL, flags | O_NONBLOCK);
#endif

        if (ret != 0) { return -RIG_EIO; }
    }
#endif

    sock->local_id = icom_network_session_local_id(sock->fd);
    sock->remote_id = 0;
    /* A new port is a new stream with its own sequence numbers. */
    icom_network_rxtrack_expect(&sock->rxtrack, 0);

    return RIG_OK;
}

/* Open the CI-V stream. The radio needs the full probe + ready handshake on
 * this socket too (same as the control socket) before it will accept the open
 * and start streaming CI-V; probe alone is not enough. */
static int icom_network_session_stage_civ_stream(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    int response_length, ret, packet_length;
    uint16_t sequence;

    ret = icom_network_session_exchange(&s->civ, ICOM_NETWORK_CTL_PROBE,
                                        ICOM_NETWORK_CTL_PRESENT, rbuf,
                                        sizeof(rbuf),
                                        &response_length);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_exchange(&s->civ, ICOM_NETWORK_CTL_READY,
                                        ICOM_NETWORK_CTL_READY, rbuf,
                                        sizeof(rbuf),
                                        &response_length);

    if (ret != RIG_OK) { return ret; }

    pthread_mutex_lock(&s->civ.lock);
    sequence = s->civ.send_sequence++;
    pthread_mutex_unlock(&s->civ.lock);
    /* the builder returns the packet length, so it is also the send length */
    packet_length = icom_network_packet_build_openclose(packet, sizeof(packet),
                    0x04, s->civ_send_sequence, sequence,
                    s->civ.local_id, s->civ.remote_id);

    if (packet_length < 0)
    {
        return packet_length;
    }

    ret = icom_network_session_send_tracked(&s->civ, packet, packet_length, 1);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: cannot open the CI-V stream\n", __func__);
    }

    return ret;
}

/* Start the keepalive/retransmit threads. Without these the session never pings
 * and never receives, so the radio drops it seconds later; a failure here is
 * fatal to the connection. */
static int icom_network_session_stage_threads(struct icom_network_session *s)
{
    int64_t now = icom_network_now_ms();

    s->stop = 0;
    /* Silence is judged from here: a slow handshake stage (retries on a lossy
     * link) must not count against a socket that was not being read. */
    s->control.last_heard_ms = now;
    s->civ.last_heard_ms = now;
    s->audio.last_heard_ms = now;

    int control_started;

    if (s->control.fail_thread_start)
    {
        s->control.fail_thread_start = 0;
        return -RIG_EIO;
    }

    control_started = pthread_create(&s->control.thread, NULL,
                                     icom_network_session_control_thread, s);

    if (control_started != 0) { return -RIG_EIO; }

    s->control.thread_running = 1;

    if (s->civ.fail_thread_start)
    {
        s->civ.fail_thread_start = 0;
        return -RIG_EIO;
    }

    int civ_started = pthread_create(&s->civ.thread, NULL,
                                     icom_network_session_civ_thread, s);

    if (civ_started != 0) { return -RIG_EIO; }

    s->civ.thread_running = 1;

    return RIG_OK;
}

/*
 * The radio buffers CI-V frames left undelivered by the previous client
 * and flushes them as soon as the new stream opens; a stale NAK among
 * them would be mistaken for the reply to this session's first command.
 * Nothing received before this session's first command can be a response
 * to it, so discard the response queue until it stays quiet. Unsolicited
 * async frames (spectrum, transceive) are routed by the receive thread's
 * callback and never enter this queue, so they are unaffected.
 */
static void icom_network_session_stage_drain_civ(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    int64_t drain_deadline = icom_network_now_ms() +
                             ICOM_NETWORK_SESSION_CIV_DRAIN_TOTAL_MS;
    int drained = 0;

    while (icom_network_now_ms() < drain_deadline)
    {
        int n = icom_network_civ_recv(s, rbuf, sizeof(rbuf),
                                      ICOM_NETWORK_SESSION_CIV_DRAIN_QUIET_MS);

        if (n <= 0)
        {
            break;
        }

        drained++;
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: drained stale CI-V frame %d (%d bytes, cmd 0x%02x)\n",
                  __func__, drained, n, n >= 5 ? rbuf[4] : 0);
    }
}

/* Give the session token back: the radio holds a slot for it otherwise. */
static void icom_network_session_send_token_remove(
    struct icom_network_session *s)
{
    int ret;

    ret = icom_network_session_send_token(s, ICOM_NETWORK_TOKEN_REMOVE, NULL);

    /* Either way the radio keeps the session slot reserved until its own
     * timeout, so say which step failed. */
    if (ret == -RIG_EPROTO)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: could not build the token-remove "
                                  "packet\n", __func__);
    }
    else if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: token remove not sent\n", __func__);
    }
}

/* Workers keep servicing their own sockets until teardown joins them. After a
 * partial startup, answer closing-packet retransmits on the remaining sockets
 * within the same grace period. */
static void icom_network_session_drain_close(struct icom_network_session *s,
        int civ_open)
{
    struct icom_network_session_socket *sockets[2];
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    int64_t deadline = icom_network_now_ms() +
                       ICOM_NETWORK_SESSION_DISCONNECT_GRACE_MS;
    int64_t remaining;
    int count = 0, next = 0;

    if (s->control.fd >= 0 && !s->control.thread_running)
    {
        sockets[count++] = &s->control;
    }

    if (civ_open && s->civ.fd >= 0 && !s->civ.thread_running)
    {
        sockets[count++] = &s->civ;
    }

    if (count == 0)
    {
        if (!s->lost)
        {
            icom_network_session_sleep_ms(ICOM_NETWORK_SESSION_DISCONNECT_GRACE_MS);
        }

        return;
    }

    while ((remaining = deadline - icom_network_now_ms()) > 0)
    {
        struct icom_network_session_socket *sock = sockets[next];
        enum icom_network_packet_kind kind;
        int n;

        if (count == 2 && remaining > ICOM_NETWORK_SESSION_CLOSE_POLL_MS)
        {
            remaining = ICOM_NETWORK_SESSION_CLOSE_POLL_MS;
        }

        n = icom_network_session_recv_timeout(sock, rbuf, sizeof(rbuf),
                                              (int)remaining);

        if (n > 0)
        {
            (void)icom_network_session_rx_common(NULL, sock, rbuf, n, &kind);
        }

        next = (next + 1) % count;
    }
}

/* A connect that fails part-way must not leave the radio holding what it has
 * already granted. Once logged in, the radio keeps a token and a session slot
 * for this client; walking away from them (the sockets just closing) makes it
 * refuse the next attempts -- with status errors, then plain timeouts -- until
 * its own timeout expires, tens of seconds later. So hand the token back and
 * disconnect, as a normal teardown does. No receive threads run yet, so the
 * control socket is serviced here for the grace period, to answer the radio's
 * retransmit request should the token-remove itself be lost. */
static void icom_network_session_abort_connect(struct icom_network_session *s)
{
    if (s->token != 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: releasing the session token after a "
                                     "failed connect\n", __func__);
        icom_network_session_send_token_remove(s);
        icom_network_session_drain_close(s, 0);
    }

    if (s->control.fd >= 0)
    {
        (void)icom_network_session_send_control(&s->control,
                                                ICOM_NETWORK_CTL_DISCONNECT);
    }

    icom_network_session_close_sockets(s);
}

/* The handshake stages in order; any failure after the control socket is up
 * gives back what the radio granted so far (see abort_connect). */
static int icom_network_session_handshake(struct icom_network_session *s)
{
    int ret;

    ret = icom_network_session_stage_control(s);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_stage_login(s);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_stage_capabilities(s);

    if (ret != RIG_OK) { return ret; }

    /* Both data sockets are created before connection_info, because the
     * request has to tell the radio which local ports to send to. */
    ret = icom_network_session_stage_open_data_socket(s, &s->civ,
            &s->civ_local_port);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_stage_open_data_socket(s, &s->audio,
            &s->audio_local_port);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_stage_connection_info(s);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_stage_reconnect_data_socket(s, &s->civ,
            s->civ_server_port);

    if (ret != RIG_OK) { return ret; }

    /* Audio is optional: an RX-only session, or one the radio gave no audio
     * port, still works for CI-V, so a failure here is not fatal. */
    if (s->audio_server_port != 0)
    {
        if (icom_network_session_stage_reconnect_data_socket(s, &s->audio,
                s->audio_server_port) != RIG_OK)
        {
            /* Never let audio_start use the provisional or blocking socket. */
            icom_network_session_socket_close(&s->audio);
            rig_debug(RIG_DEBUG_WARN, "%s: audio socket not connected\n", __func__);
            icom_network_session_socket_close(&s->audio);
            s->audio_server_port = 0;
        }
    }
    else
    {
        icom_network_session_socket_close(&s->audio);
    }

    return icom_network_session_stage_civ_stream(s);
}

/* The connect itself; the caller holds transport_lock for writing. */
static int icom_network_session_connect_locked(struct icom_network_session *s)
{
    int ret;

    if (s->connected) { return -RIG_EINVAL; }

    ret = icom_network_session_handshake(s);

    if (ret != RIG_OK)
    {
        icom_network_session_abort_connect(s);
        return ret;
    }

    /* A new worker may receive a disconnect immediately. Hold it at
     * mark_lost until both workers have started and the generation is live. */
    pthread_mutex_lock(&s->loss_lock);
    ret = icom_network_session_stage_threads(s);

    if (ret == RIG_OK)
    {
        s->previous_loss_reason = s->loss_reason;
        s->loss_reason = RIG_COMM_REASON_NONE;
        s->lost = 0;
        s->generation++;
        s->connected = 1;
    }

    pthread_mutex_unlock(&s->loss_lock);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: cannot start %s thread\n", __func__,
                  s->control.thread_running ? "CI-V" : "control");
        icom_network_session_teardown(s);
        return ret;
    }

    s->audio_rx_users = 0;
    s->audio_tx_users = 0;
    icom_network_session_stage_drain_civ(s);

    if (s->config.auto_reconnect && !s->reconnect_running)
    {
        s->stop_reconnect = 0;

        if (pthread_create(&s->reconnect_thread, NULL,
                           icom_network_session_reconnect_thread, s) == 0)
        {
            s->reconnect_running = 1;
        }
        else
        {
            /* Not fatal: the session works, it just will not self-heal. */
            rig_debug(RIG_DEBUG_WARN, "%s: cannot start reconnect thread\n",
                      __func__);
        }
    }

    return RIG_OK;
}

int icom_network_session_connect(struct icom_network_session *s)
{
    int ret;

    /* An application connect runs to completion: forget the stop request an
     * earlier disconnect left behind, or this handshake would abort itself. */
    s->stop_reconnect = 0;
    pthread_rwlock_wrlock(&s->transport_lock);
    ret = icom_network_session_connect_locked(s);
    pthread_rwlock_unlock(&s->transport_lock);

    return ret;
}

int icom_network_civ_send(struct icom_network_session *s,
                          const unsigned char *frame, int length)
{
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    uint16_t sequence, send_sequence;
    int packet_length, ret = -RIG_EIO;

    if (length <= 0 || (size_t)length > ICOM_NETWORK_SESSION_PACKET_MAX - 0x15)
    {
        return -RIG_EINVAL;
    }

    /* Busy means the reconnect thread is replacing the sockets: there is no
     * session to send on right now. */
    if (pthread_rwlock_tryrdlock(&s->transport_lock) != 0)
    {
        return -RIG_EIO;
    }

    if (!s->connected)
    {
        pthread_rwlock_unlock(&s->transport_lock);
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&s->civ.lock);
    sequence = s->civ.send_sequence++;
    send_sequence = s->civ_send_sequence++;
    packet_length = icom_network_packet_build_civ(packet, sizeof(packet), frame,
                    (size_t)length,
                    0xc1, send_sequence, sequence, s->civ.local_id,
                    s->civ.remote_id);

    if (packet_length > 0)
    {
        if (icom_network_txbuf_add(&s->civ.txbuf, sequence, packet,
                                   packet_length, icom_network_now_ms()) != 0)
        {
            rig_debug(RIG_DEBUG_WARN,
                      "%s: CI-V sequence %u not retained for retransmit\n",
                      __func__, (unsigned)sequence);
        }

        /* Kept for a retransmit request either way; the command itself
         * fails at once rather than waiting for a reply that cannot come. */
        if (icom_network_session_send_raw(&s->civ, packet, (size_t)packet_length)
                == RIG_OK && !icom_network_session_socket_failing(&s->civ))
        {
            ret = length;
        }
    }

    pthread_mutex_unlock(&s->civ.lock);
    pthread_rwlock_unlock(&s->transport_lock);

    return ret;
}

int icom_network_civ_recv(struct icom_network_session *s,
                          unsigned char *buf, size_t buffer_length, int timeout_ms)
{
    int ret = -RIG_ETIMEOUT;
    struct timespec ts;

    icom_network_deadline_from_now(&ts, timeout_ms);

    pthread_mutex_lock(&s->civ_rx_lock);

    while (s->civ_rx_count == 0)
    {
        if (pthread_cond_timedwait(&s->civ_rx_cond, &s->civ_rx_lock, &ts) != 0)
        {
            break;
        }
    }

    if (s->civ_rx_count > 0)
    {
        size_t n = s->civ_rx_q[s->civ_rx_tail].length;

        if (n > buffer_length) { n = buffer_length; }

        memcpy(buf, s->civ_rx_q[s->civ_rx_tail].data, n);
        s->civ_rx_tail = (s->civ_rx_tail + 1) % ICOM_NETWORK_SESSION_CIV_QUEUE_LENGTH;
        s->civ_rx_count--;
        ret = (int)n;
    }

    pthread_mutex_unlock(&s->civ_rx_lock);

    return ret;
}

static int icom_network_audio_start_locked(struct icom_network_session *s);
static void icom_network_audio_stop_locked(struct icom_network_session *s);

/* Forget what the receive queue holds, and the losses recorded with it: a new
 * reader starts from the audio arriving now, not from what piled up before. */
static void icom_network_session_audio_flush_queue(struct icom_network_session
        *s)
{
    pthread_mutex_lock(&s->audio_rx_lock);
    s->audio_rx_head = 0;
    s->audio_rx_tail = 0;
    s->audio_rx_count = 0;
    pthread_mutex_unlock(&s->audio_rx_lock);
}

static int icom_network_audio_start_impl(struct icom_network_session *s,
        enum icom_network_audio_user user,
        unsigned *generation, uint64_t *tx_epoch)
{
    int ret = RIG_OK;

    if (pthread_rwlock_tryrdlock(&s->transport_lock) != 0)
    {
        return -RIG_EIO;   /* being re-established */
    }

    pthread_mutex_lock(&s->audio_state_lock);

    if (user == ICOM_NETWORK_AUDIO_RX && s->audio_rx_users > 0)
    {
        /* One receive queue: two readers would each get every other
         * payload, and both would report the other's share as lost. */
        rig_debug(RIG_DEBUG_ERR, "%s: the audio flow already has a receiver\n",
                  __func__);
        ret = -RIG_EINVAL;
    }
    else if (s->audio_rx_users + s->audio_tx_users == 0)
    {
        /* Flushes the queue before the handshake; flushing it again here
         * would drop what the receive thread has queued since. */
        ret = icom_network_audio_start_locked(s);
    }
    else if (user == ICOM_NETWORK_AUDIO_RX)
    {
        /* A transmit-only flow fills the queue with nobody reading it. */
        icom_network_session_audio_flush_queue(s);
    }

    if (ret == RIG_OK)
    {
        if (user == ICOM_NETWORK_AUDIO_RX)
        {
            s->audio_rx_users++;
        }
        else
        {
            /* Each TX lifetime gets a fresh epoch and starts with an empty
             * replay buffer, evicting any prior TX attempt even when an old
             * handle is still finishing teardown concurrently. */
            pthread_mutex_lock(&s->audio.lock);
            icom_network_audio_invalidate_locked(s);

            if (tx_epoch) { *tx_epoch = s->audio_tx_epoch; }

            pthread_mutex_unlock(&s->audio.lock);
            s->audio_tx_users++;
        }

        if (generation) { *generation = s->generation; }
    }

    pthread_mutex_unlock(&s->audio_state_lock);
    pthread_rwlock_unlock(&s->transport_lock);

    return ret;
}

int icom_network_audio_start(struct icom_network_session *s,
                             enum icom_network_audio_user user,
                             unsigned *generation)
{
    return icom_network_audio_start_impl(s, user, generation, NULL);
}

int icom_network_audio_tx_start(struct icom_network_session *s,
                                unsigned *generation, uint64_t *tx_epoch)
{
    return icom_network_audio_start_impl(s, ICOM_NETWORK_AUDIO_TX,
                                         generation, tx_epoch);
}

void icom_network_audio_tx_fence(struct icom_network_session *s,
                                 unsigned generation, uint64_t tx_epoch)
{
    if (pthread_rwlock_tryrdlock(&s->transport_lock) != 0) { return; }

    if (generation == s->generation)
    {
        pthread_mutex_lock(&s->audio.lock);

        if (tx_epoch == 0 || tx_epoch == s->audio_tx_epoch)
        {
            icom_network_audio_invalidate_locked(s);
        }

        pthread_mutex_unlock(&s->audio.lock);
    }

    pthread_rwlock_unlock(&s->transport_lock);
}

static int icom_network_audio_start_locked(struct icom_network_session *s)
{
    uint8_t rbuf[ICOM_NETWORK_SESSION_PACKET_MAX];
    int response_length, ret;

    if (!s->connected || s->audio.fd < 0 || s->audio_server_port == 0)
    {
        return -RIG_EINVAL;
    }

    if (s->audio_active) { return RIG_OK; }

    icom_network_session_audio_flush_queue(s);

    /* A new flow starts its own sequence: forget the previous one, and learn
     * the packet sizes afresh. One 20 ms frame of the negotiated codec is
     * split into payloads of at most ICOM_NETWORK_AUDIO_MAX_PAYLOAD. */
    {
        uint32_t frame_bytes = s->config.sample_rate
                               * ICOM_NETWORK_AUDIO_FRAME_MS / 1000
                               * (uint32_t)icom_network_codec_sample_bytes(
                                   s->config.rx_codec)
                               * (uint32_t)icom_network_codec_channels(
                                   s->config.rx_codec);
        uint32_t phases = (frame_bytes + ICOM_NETWORK_AUDIO_MAX_PAYLOAD - 1)
                          / ICOM_NETWORK_AUDIO_MAX_PAYLOAD;

        if (phases < 1) { phases = 1; }

        if (phases > ICOM_NETWORK_SESSION_AUDIO_PHASES_MAX)
        {
            phases = ICOM_NETWORK_SESSION_AUDIO_PHASES_MAX;
        }

        stream_reorder_reset(s->audio_reorder);
        memset(&s->audio_pending_loss, 0, sizeof(s->audio_pending_loss));
        memset(s->audio_phase_bytes, 0, sizeof(s->audio_phase_bytes));
        s->audio_phase_count = phases;
    }

    /* audio stream open: just the probe + ready handshake. The
     * audio stream (unlike CI-V) uses no openclose packet; the radio starts
     * streaming after the handshake. */
    ret = icom_network_session_exchange(&s->audio, ICOM_NETWORK_CTL_PROBE,
                                        ICOM_NETWORK_CTL_PRESENT, rbuf,
                                        sizeof(rbuf), &response_length);

    if (ret != RIG_OK) { return ret; }

    ret = icom_network_session_exchange(&s->audio, ICOM_NETWORK_CTL_READY,
                                        ICOM_NETWORK_CTL_READY, rbuf,
                                        sizeof(rbuf), &response_length);

    if (ret != RIG_OK) { return ret; }

    /* the stream's silence is judged from now */
    s->audio.last_heard_ms = icom_network_now_ms();
    s->audio.error_since_ms = 0;
    s->audio_active = 1;

    if (pthread_create(&s->audio.thread, NULL, icom_network_session_audio_thread,
                       s) != 0)
    {
        s->audio_active = 0;
        return -RIG_EIO;
    }

    s->audio.thread_running = 1;
    return RIG_OK;
}

void icom_network_audio_stop(struct icom_network_session *s,
                             enum icom_network_audio_user user,
                             unsigned generation)
{
    /* Busy means the reconnect thread is replacing the sockets: its teardown
     * stops the flow, and the new connection starts with no users. */
    if (pthread_rwlock_tryrdlock(&s->transport_lock) != 0) { return; }

    pthread_mutex_lock(&s->audio_state_lock);

    /* A user from an earlier connection: the flow it used is already gone. */
    if (generation == s->generation)
    {
        int *users = user == ICOM_NETWORK_AUDIO_RX ? &s->audio_rx_users
                     : &s->audio_tx_users;

        if (*users > 0) { (*users)--; }

        if (user == ICOM_NETWORK_AUDIO_TX && s->audio_tx_users == 0)
        {
            /* A closed or aborted TX lifetime must not remain eligible for
             * retransmission while duplex RX keeps the audio socket alive. */
            pthread_mutex_lock(&s->audio.lock);
            icom_network_audio_invalidate_locked(s);
            pthread_mutex_unlock(&s->audio.lock);
        }

        /* The last one out stops the flow, so the radio does not stream to a
         * session nobody reads. */
        if (s->audio_rx_users + s->audio_tx_users == 0)
        {
            icom_network_audio_stop_locked(s);
        }
    }

    pthread_mutex_unlock(&s->audio_state_lock);
    pthread_rwlock_unlock(&s->transport_lock);
}

static void icom_network_audio_stop_locked(struct icom_network_session *s)
{
    uint8_t packet[0x16];
    uint16_t sequence;
    int packet_length;

    if (!s->audio_active) { return; }

    s->audio_active = 0;

    if (s->audio.thread_running)
    {
        pthread_join(s->audio.thread, NULL);
        s->audio.thread_running = 0;
    }

    /* tell the server to stop streaming */
    pthread_mutex_lock(&s->audio.lock);
    sequence = s->audio.send_sequence++;
    pthread_mutex_unlock(&s->audio.lock);
    packet_length = icom_network_packet_build_openclose(packet, sizeof(packet),
                    0x00, 0, sequence, s->audio.local_id, s->audio.remote_id);

    /* Neither failure is fatal -- we are stopping anyway -- but the radio then
     * holds the audio stream open for its own timeout and rejects a quick
     * reconnect, so both are worth naming separately. */
    if (packet_length < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: could not build the audio stream-close "
                  "packet\n", __func__);
    }
    else if (icom_network_session_send_tracked(&s->audio, packet, packet_length,
             0) != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: audio stream close not sent\n", __func__);
    }
}

int icom_network_audio_recv(struct icom_network_session *s,
                            unsigned generation, unsigned char *buf,
                            size_t buffer_length, int timeout_ms,
                            struct icom_network_audio_loss *loss)
{
    int ret = -RIG_ETIMEOUT;
    struct timespec ts;

    if (loss) { memset(loss, 0, sizeof(*loss)); }

    icom_network_deadline_from_now(&ts, timeout_ms);

    pthread_mutex_lock(&s->audio_rx_lock);

    /* The generation is checked again after every wait: audio queued by a
     * newer connection's flow belongs to that connection's reader. */
    while (s->audio_rx_count == 0 && s->generation == generation)
    {
        if (pthread_cond_timedwait(&s->audio_rx_cond, &s->audio_rx_lock, &ts)
                != 0)
        {
            break;
        }
    }

    if (s->generation != generation)
    {
        ret = -RIG_EIO;
    }
    else if (s->audio_rx_count > 0)
    {
        size_t n = s->audio_rx_q[s->audio_rx_tail].length;

        if (n > buffer_length) { n = buffer_length; }

        memcpy(buf, s->audio_rx_q[s->audio_rx_tail].data, n);

        if (loss) { *loss = s->audio_rx_q[s->audio_rx_tail].loss; }

        s->audio_rx_tail = (s->audio_rx_tail + 1) %
                           ICOM_NETWORK_SESSION_AUDIO_QUEUE_LENGTH;
        s->audio_rx_count--;
        ret = (int)n;
    }

    pthread_mutex_unlock(&s->audio_rx_lock);

    return ret;
}

/* The transport read lock pins fd for one slice. Never wait with the audio
 * lock held: the receiver and a replacement TX need it to retire this epoch. */
static int icom_network_audio_wait_writable(int fd)
{
#ifdef __MINGW32__
    fd_set writes;
    struct timeval timeout = { 0, 1000 };
    FD_ZERO(&writes);
    FD_SET(fd, &writes);
    int ready = select(0, NULL, &writes, NULL, &timeout);
#else
    struct pollfd pfd = { fd, POLLOUT, 0 };
    int ready = poll(&pfd, 1, 1);

    if (ready < 0 && errno == EINTR) { return 0; }

    if (ready > 0 && (pfd.revents & POLLNVAL)) { return EBADF; }

#endif
    /* Readiness is only a hint. The next send reports any socket error. */
    return ready < 0 ? icom_network_session_socket_error() : 0;
}

static int64_t icom_network_tx_now(const struct icom_network_tx_test_io *io)
{
    return io->now ? io->now(io->ctx) : icom_network_now_ms();
}

/* A dropped sequence can be in the middle of a requested range. Retain an
 * IDLE in its place so the radio can advance without receiving unsent audio. */
static void icom_network_audio_finish_locked(struct icom_network_session *s,
        const uint8_t *packet, size_t length, int submitted)
{
    uint8_t idle[ICOM_NETWORK_HEADER_LEN];
    uint16_t sequence = s->audio_pending_sequence;
    s->audio_tx_pending = 0;

    if (!submitted)
    {
        icom_network_packet_build_control(idle, sizeof(idle),
                                          ICOM_NETWORK_CTL_IDLE, sequence, s->audio.local_id,
                                          s->audio.remote_id);
        packet = idle;
        length = sizeof(idle);
    }

    if (icom_network_txbuf_add(&s->audio.txbuf, sequence, packet, length,
                               icom_network_now_ms()) != 0)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: audio sequence %u not retained for retransmit\n",
                  __func__, (unsigned)sequence);
    }
}

int icom_network_audio_tx_send(struct icom_network_session *s,
                               unsigned generation, uint64_t tx_epoch,
                               const unsigned char *buf, size_t length,
                               int (*allow_send)(void *ctx), void *ctx)
{
    uint8_t packet[ICOM_NETWORK_SESSION_PACKET_MAX];
    struct icom_network_tx_test_io io = { 0 };
    int64_t deadline = 0;
    int packet_length = 0, wait_error = 0, waited_writable = 0;
    int ret = -RIG_EIO;

    if (!buf || length == 0 || length > sizeof(packet) - 0x18)
    {
        return -RIG_EINVAL;
    }

    for (;;)
    {
        ssize_t sent;
        int error = 0;

        if (pthread_rwlock_tryrdlock(&s->transport_lock) != 0)
        {
            return -RIG_EIO;
        }

        pthread_mutex_lock(&s->audio.lock);

        if (s->generation != generation || s->lost || s->stop_reconnect
                || !s->connected)
        {
            break;
        }

        if (!s->audio_active)
        {
            ret = -RIG_EINVAL;
            break;
        }

        /* A zero epoch is a wildcard only at the legacy caller's first
         * attempt. Every retry belongs to the captured lifetime. */
        if (!packet_length && !tx_epoch) { tx_epoch = s->audio_tx_epoch; }

        if (tx_epoch != s->audio_tx_epoch
                || (!packet_length && s->audio_tx_pending))
        {
            ret = -RIG_ENAVAIL;
            break;
        }

        if (allow_send && !allow_send(ctx))
        {
            icom_network_audio_invalidate_locked(s);
            ret = -RIG_ENAVAIL;
            break;
        }

        if (!packet_length)
        {
            packet_length = icom_network_packet_build_audio(packet, sizeof(packet),
                buf, length, 0x0080, s->audio_send_sequence,
                s->audio.send_sequence, s->audio.local_id,
                s->audio.remote_id);

            if (packet_length <= 0) { break; }

            s->audio_pending_sequence = s->audio.send_sequence++;
            s->audio_send_sequence++;
            s->audio_tx_pending = 1;
            io = s->tx_test_io;
            deadline = icom_network_tx_now(&io) + ICOM_NETWORK_AUDIO_RETRY_MS;
        }
        else if (wait_error)
        {
            icom_network_session_note_error(&s->audio, "wait", wait_error);
            icom_network_audio_finish_locked(s, packet, packet_length, 0);
            break;
        }
        else if (icom_network_tx_now(&io) >= deadline)
        {
            icom_network_audio_finish_locked(s, packet, packet_length, 0);
            ret = -RIG_ETIMEOUT;
            break;
        }

        if (s->fail_next_audio_send)
        {
            s->fail_next_audio_send = 0;
            sent = 0;
        }
        else
        {
            if (io.error) { error = io.error(io.ctx, packet, packet_length); }

            sent = error ? -1 : icom_network_session_send_once(&s->audio, packet,
                packet_length, &error);
        }

        if (sent == packet_length)
        {
            icom_network_audio_finish_locked(s, packet, packet_length, 1);
            ret = (int)length;
            break;
        }

#ifdef __MINGW32__
        int interrupted = 0;
        int busy = error == WSAEWOULDBLOCK;
        int full = error == WSAENOBUFS;
#else
        int interrupted = error == EINTR;
        int busy = error == EAGAIN || error == EWOULDBLOCK;
        int full = error == ENOBUFS;
#endif

        if (sent >= 0 || !(busy || full || interrupted))
        {
            if (sent < 0)
            {
                icom_network_session_note_error(&s->audio, "send", error);
            }

            icom_network_audio_finish_locked(s, packet, packet_length, 0);
            break;
        }

        pthread_mutex_unlock(&s->audio.lock);

        /* Repeated POLLOUT can mean room for less than a whole datagram. */
        int backoff = full || (busy && waited_writable);
        waited_writable = busy && !backoff;

        if (waited_writable)
        {
            wait_error = icom_network_audio_wait_writable(s->audio.fd);
        }

        pthread_rwlock_unlock(&s->transport_lock);

        if (backoff) { icom_network_session_sleep_ms(1); }

        if (!interrupted && io.wait) { io.wait(io.ctx); }
    }

    pthread_mutex_unlock(&s->audio.lock);
    pthread_rwlock_unlock(&s->transport_lock);
    return ret;
}

int icom_network_audio_send(struct icom_network_session *s,
                            unsigned generation, const unsigned char *buf,
                            size_t length)
{
    return icom_network_audio_tx_send(s, generation, 0, buf, length,
                                      NULL, NULL);
}

/* Send an openclose "stop" (magic 0x00) on a data socket, as a tracked packet
 * so a retransmit request can be serviced. */
static void icom_network_session_send_stream_close(struct
        icom_network_session_socket *sock)
{
    uint8_t packet[0x16];
    uint16_t sequence;
    int packet_length;
    pthread_mutex_lock(&sock->lock);
    sequence = sock->send_sequence++;
    pthread_mutex_unlock(&sock->lock);
    packet_length = icom_network_packet_build_openclose(packet, sizeof(packet),
                    0x00, 0, sequence, sock->local_id, sock->remote_id);

    if (packet_length < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: could not build the stream-close packet\n",
                  __func__);
    }
    else if (icom_network_session_send_tracked(sock, packet, packet_length,
             1) != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: stream close not sent\n", __func__);
    }
}

static void icom_network_session_teardown(struct icom_network_session *s)
{
    if (s->control.fd < 0) { return; }

    /* The transport writer excludes new sends. The audio receiver can
     * still service replay requests during the close grace period. */
    pthread_mutex_lock(&s->audio.lock);
    icom_network_audio_invalidate_locked(s);
    pthread_mutex_unlock(&s->audio.lock);

    /* Tear down in the order the radio expects, and crucially send every
     * close/token-remove while the per-socket threads are still running, so
     * they can service the radio's retransmit requests for these tracked
     * packets. Closing after the threads stop would leave those requests
     * unanswered, and the radio then holds the CI-V (2 s) and audio (30 s)
     * streams open and rejects a quick reconnect. */

    /* close the CI-V stream (the audio stream uses no openclose; it is closed
     * by the control DISCONNECT below) */
    icom_network_session_send_stream_close(&s->civ);

    /* release the session slot with a token-remove on the control socket */
    icom_network_session_send_token_remove(s);

    icom_network_session_drain_close(s, 1);

    /* control DISCONNECT on every socket */
    if (s->audio.fd >= 0)
    {
        (void)icom_network_session_send_control(&s->audio, ICOM_NETWORK_CTL_DISCONNECT);
    }

    (void)icom_network_session_send_control(&s->civ, ICOM_NETWORK_CTL_DISCONNECT);
    (void)icom_network_session_send_control(&s->control, ICOM_NETWORK_CTL_DISCONNECT);

    /* now stop the threads */
    s->stop = 1;
    s->audio_active = 0;

    if (s->audio.thread_running)
    {
        pthread_join(s->audio.thread, NULL);
        s->audio.thread_running = 0;
    }

    if (s->control.thread_running)
    {
        pthread_join(s->control.thread, NULL);
        s->control.thread_running = 0;
    }

    if (s->civ.thread_running)
    {
        pthread_join(s->civ.thread, NULL);
        s->civ.thread_running = 0;
    }

    pthread_mutex_lock(&s->loss_lock);
    s->connected = 0;
    pthread_mutex_unlock(&s->loss_lock);
    icom_network_session_close_sockets(s);
}

/* Tear the transport down and stand it back up. The sockets must be closed
 * before connect() reopens them, or the old descriptors leak. */
static int icom_network_session_reestablish(struct icom_network_session *s)
{
    int ret;

    /* Exclusive: an application call must not send on a socket while it is
     * closed and a new one, possibly with the same descriptor, opened. */
    pthread_rwlock_wrlock(&s->transport_lock);
    icom_network_session_teardown(s);
    ret = icom_network_session_connect_locked(s);
    pthread_rwlock_unlock(&s->transport_lock);

    return ret;
}

/* Opt-in background reconnect. Waits for the session to die, then retries the
 * full handshake with a growing delay until it succeeds or the session is torn
 * down for good. Open streams are not re-attached: the new session has fresh
 * sequence numbers and possibly different ports, so the application reopens
 * them. */
static void *icom_network_session_reconnect_thread(void *arg)
{
    struct icom_network_session *s = arg;
    int delay_ms = ICOM_NETWORK_SESSION_RECONNECT_MIN_MS;

    while (!s->stop_reconnect)
    {
        int64_t wake;

        if (!s->lost)
        {
            icom_network_session_sleep_ms(200);
            continue;
        }

        rig_debug(RIG_DEBUG_WARN, "%s: reconnecting in %d ms\n", __func__,
                  delay_ms);

        /* sleep in slices so a teardown does not wait out the whole backoff */
        wake = icom_network_now_ms() + delay_ms;

        while (!s->stop_reconnect && icom_network_now_ms() < wake)
        {
            icom_network_session_sleep_ms(100);
        }

        if (s->stop_reconnect) { break; }

        if (icom_network_session_reestablish(s) == RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: session re-established\n", __func__);
            delay_ms = ICOM_NETWORK_SESSION_RECONNECT_MIN_MS;

            if (s->before_recovery_cb)
            {
                s->before_recovery_cb(s, s->before_recovery_ctx);
            }

            icom_network_session_notify(s, RIG_COMM_REASON_NONE);
        }
        else
        {
            delay_ms *= 2;

            if (delay_ms > ICOM_NETWORK_SESSION_RECONNECT_MAX_MS)
            {
                delay_ms = ICOM_NETWORK_SESSION_RECONNECT_MAX_MS;
            }
        }
    }

    return NULL;
}

void icom_network_session_disconnect(struct icom_network_session *s)
{
    /* Stop reconnecting first: a teardown is deliberate, and the thread would
     * otherwise race to rebuild what we are dismantling. The flag also cuts
     * short a handshake the thread is in the middle of, so this does not wait
     * out its timeouts. */
    s->stop_reconnect = 1;

    if (s->reconnect_running)
    {
        pthread_join(s->reconnect_thread, NULL);
        s->reconnect_running = 0;
    }

    pthread_rwlock_wrlock(&s->transport_lock);
    icom_network_session_teardown(s);
    pthread_rwlock_unlock(&s->transport_lock);
}

void icom_network_session_free(struct icom_network_session *s)
{
    if (s == NULL) { return; }

    /* Always, not only when connected: during a reconnect the session is
     * not connected, yet the reconnect thread still holds it, and a connect
     * that failed part-way may have left threads to join. */
    icom_network_session_disconnect(s);

    pthread_mutex_destroy(&s->control.lock);
    pthread_mutex_destroy(&s->civ.lock);
    pthread_mutex_destroy(&s->audio.lock);
    pthread_mutex_destroy(&s->civ_rx_lock);
    pthread_cond_destroy(&s->civ_rx_cond);
    pthread_mutex_destroy(&s->audio_rx_lock);
    pthread_cond_destroy(&s->audio_rx_cond);
    pthread_mutex_destroy(&s->loss_lock);
    pthread_mutex_destroy(&s->notify_lock);
    pthread_mutex_destroy(&s->audio_state_lock);
    pthread_rwlock_destroy(&s->transport_lock);
    stream_reorder_free(s->audio_reorder);
#ifdef __MINGW32__

    if (s->wsa_started) { WSACleanup(); }

#endif
    free(s);
}
