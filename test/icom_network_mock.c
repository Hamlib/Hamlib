/*
 *  Hamlib Icom network radio mock, shared by the network test suites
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

/* In-process mock of an Icom network radio. See icom_network_mock.h. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "icom_network_mock.h"

#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>

#include "hamlib/rig.h"
#include "icom_defs.h"
#include "network_proto.h"
#include "network_seqbuf.h"

const uint8_t mock_freq_resp[] =
{ 0xfe, 0xfe, 0xe0, 0x98, 0x03, 0x00, 0x60, 0x06, 0x14, 0x00, 0xfd };

static const uint8_t mock_nak[] = { 0xfe, 0xfe, 0xe0, 0x98, 0xfa, 0xfd };

#define MOCK_PREVIOUS_CLIENT_ID 0x0a0b0c0du

/* canned spectrum-scope (async) frame: cmd 0x27 subcmd 0x00 */
const uint8_t mock_spectrum[] =
{ 0xfe, 0xfe, 0xe0, 0x98, 0x27, 0x00, 0x01, 0x02, 0x03, 0x04, 0xfd };

/* canned LPCM16 audio payload (8 little-endian 16-bit samples) */
const uint8_t mock_audio[] =
{
    0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04,
    0x00, 0x05, 0x00, 0x06, 0x00, 0x07, 0x00, 0x08
};

/* Winsock's sendto()/recvfrom() take char buffers where POSIX takes void,
 * so pass the mock's uint8_t packets through these to keep MinGW quiet. */
static ssize_t mock_sendto(int fd, const void *buf, size_t length, int flags,
                           const struct sockaddr *to, socklen_t to_length)
{
    return sendto(fd, (const char *)buf, length, flags, to, to_length);
}

static ssize_t mock_recvfrom(int fd, void *buf, size_t length, int flags,
                             struct sockaddr *from, socklen_t *from_length)
{
    return recvfrom(fd, (char *)buf, length, flags, from, from_length);
}

uint16_t bind_ephemeral(int *out_fd)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    socklen_t addr_length = sizeof(sa);

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    getsockname(fd, (struct sockaddr *)&sa, &addr_length);
    *out_fd = fd;
    return ntohs(sa.sin_port);
}

static void mock_send_control(int fd, struct sockaddr_in *to, uint16_t ctl,
                              uint32_t rcvd)
{
    uint8_t p[ICOM_NETWORK_HEADER_LEN];
    icom_network_packet_build_control(p, sizeof(p), ctl, 0, MOCK_SERVER_ID,
                                      rcvd);
    mock_sendto(fd, p, sizeof(p), 0, (struct sockaddr *)to, sizeof(*to));
}

/* Send a control-socket packet the way the radio sends its tracked ones: with
 * the next sequence number, kept for retransmission. drop simulates losing it
 * on the way (it is still numbered and kept). Without ctrl_tracked, packets go
 * out untracked with sequence 0, as before. */
static void mock_ctrl_send(struct mock_server *m, struct sockaddr_in *to,
                           socklen_t to_length, uint8_t *buf, size_t length,
                           int drop)
{
    if (m->ctrl_tracked)
    {
        uint16_t sequence = m->ctrl_sequence++;
        int slot = m->ctrl_sent_head;

        icom_network_put_le16(buf + ICOM_NETWORK_OFF_SEQUENCE, sequence);

        if (length <= sizeof(m->ctrl_sent[0].data))
        {
            m->ctrl_sent[slot].sequence = sequence;
            m->ctrl_sent[slot].length = (uint16_t)length;
            memcpy(m->ctrl_sent[slot].data, buf, length);
            m->ctrl_sent_head = (slot + 1) % 16;
        }
    }

    if (!drop)
    {
        mock_sendto(m->ctrl_fd, buf, length, 0, (struct sockaddr *)to,
                    to_length);
    }
}

/* Resend the kept control packets a retransmit request names. */
static void mock_ctrl_retransmit(struct mock_server *m, const uint8_t *buf,
                                 int n)
{
    int count = (n - ICOM_NETWORK_HEADER_LEN) / 4;
    int i, j;

    m->ctrl_retransmit_requests++;

    for (i = 0; i < (count > 0 ? count : 1); i++)
    {
        uint16_t want = count > 0
                        ? icom_network_get_le16(buf + ICOM_NETWORK_HEADER_LEN + i * 4)
                        : icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        for (j = 0; j < 16; j++)
        {
            if (m->ctrl_sent[j].length > 0 && m->ctrl_sent[j].sequence == want)
            {
                mock_sendto(m->ctrl_fd, m->ctrl_sent[j].data,
                            m->ctrl_sent[j].length, 0,
                            (struct sockaddr *)&m->ctrl_peer,
                            m->ctrl_peer_length);
            }
        }
    }
}

/* 1 when a tracked request with this sequence was already received. */
static int mock_ctrl_resend_seen(struct mock_server *m, const uint8_t *buf)
{
    uint16_t sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);
    int i;

    for (i = 0; i < m->ctrl_seen_count; i++)
    {
        if (m->ctrl_seen[i] == sequence) { return 1; }
    }

    if (m->ctrl_seen_count < 32) { m->ctrl_seen[m->ctrl_seen_count++] = sequence; }

    return 0;
}

static int64_t mock_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --- unsolicited server -> client traffic, driven by the test --- */

/* Sent before the select so it fires whether or not the client is talking. */
static void mock_send_unsolicited(struct mock_server *m)
{
    uint8_t packet[64];
    int pl;

    if (m->go_silent) { return; }

    /* The radio's tracked idles, which reveal a lost reply by the gap. Like
     * the radio, it sends none before the login reply, which is therefore its
     * first tracked packet. */
    if (m->ctrl_tracked && m->ctrl_peer_length > 0 && m->ctrl_logged_in
            && mock_now_ms() - m->ctrl_last_idle_ms >= 100)
    {
        uint8_t idle[ICOM_NETWORK_HEADER_LEN];

        icom_network_packet_build_control(idle, sizeof(idle), ICOM_NETWORK_CTL_IDLE,
                                          0, MOCK_SERVER_ID, m->ctrl_client_id);
        mock_ctrl_send(m, &m->ctrl_peer, m->ctrl_peer_length, idle, sizeof(idle),
                       0);
        m->ctrl_last_idle_ms = mock_now_ms();
    }

    if (m->civ_peer_length > 0 && m->civ_idle_ms > 0 && !m->civ_silent
            && !m->civ_pings_only && m->civ_fd >= 0
            && mock_now_ms() - m->civ_last_idle_ms >= m->civ_idle_ms)
    {
        uint8_t idle[ICOM_NETWORK_HEADER_LEN];

        icom_network_packet_build_control(idle, sizeof(idle), ICOM_NETWORK_CTL_IDLE,
                                          m->civ_sequence++, MOCK_SERVER_ID,
                                          m->civ_client_id);
        mock_sendto(m->civ_fd, idle, sizeof(idle), 0,
                    (struct sockaddr *)&m->civ_peer, m->civ_peer_length);
        m->civ_last_idle_ms = mock_now_ms();
    }

    if (m->civ_peer_length > 0 && m->ask_retransmit)
    {
        uint16_t want = (uint16_t)m->retransmit_sequence;

        if (m->retransmit_last > m->retransmit_sequence)
        {
            pl = ICOM_NETWORK_HEADER_LEN + 4;
            icom_network_packet_build_header(packet, sizeof(packet), pl,
                                             ICOM_NETWORK_PACKET_TYPE_RETRANSMIT, 0,
                                             MOCK_SERVER_ID, m->civ_client_id);
            icom_network_put_le16(packet + ICOM_NETWORK_HEADER_LEN, want);
            icom_network_put_le16(packet + ICOM_NETWORK_HEADER_LEN + 2,
                                  (uint16_t)m->retransmit_last);
        }
        else
        {
            pl = icom_network_packet_build_retransmit(packet, sizeof(packet), &want, 1,
                    MOCK_SERVER_ID, m->civ_client_id);
        }

        m->ask_retransmit = 0;

        if (pl > 0)
        {
            mock_sendto(m->civ_fd, packet, pl, 0,
                        (struct sockaddr *)&m->civ_peer, m->civ_peer_length);
        }
    }

    if (m->civ_peer_length > 0 && m->ask_ping)
    {
        pl = icom_network_packet_build_ping(packet, sizeof(packet), 0x00, 0x1234,
                                            m->civ_sequence++, MOCK_SERVER_ID,
                                            m->civ_client_id);
        m->ask_ping = 0;

        if (pl > 0)
        {
            mock_sendto(m->civ_fd, packet, pl, 0,
                        (struct sockaddr *)&m->civ_peer, m->civ_peer_length);
        }
    }

    if (m->audio_peer_length > 0 && m->ask_audio_retransmit)
    {
        uint16_t want = (uint16_t)m->audio_retransmit_sequence;
        uint16_t last = (uint16_t)m->audio_retransmit_last;

        if (last > want)
        {
            pl = ICOM_NETWORK_HEADER_LEN + 4;
            icom_network_packet_build_header(packet, sizeof(packet), pl,
                                             ICOM_NETWORK_PACKET_TYPE_RETRANSMIT, 0, MOCK_SERVER_ID,
                                             m->audio_client_id);
            icom_network_put_le16(packet + ICOM_NETWORK_HEADER_LEN, want);
            icom_network_put_le16(packet + ICOM_NETWORK_HEADER_LEN + 2, last);
        }
        else if (last)
        {
            uint16_t requests[2] = { want, last };
            pl = icom_network_packet_build_retransmit(packet, sizeof(packet),
                requests, 2, MOCK_SERVER_ID, m->audio_client_id);
        }
        else
        {
            pl = icom_network_packet_build_retransmit(packet, sizeof(packet),
                &want, 1, MOCK_SERVER_ID, m->audio_client_id);
        }

        m->ask_audio_retransmit = 0;

        if (pl > 0)
        {
            mock_sendto(m->audio_fd, packet, pl, 0,
                        (struct sockaddr *)&m->audio_peer,
                        m->audio_peer_length);
        }
    }

    if (m->announce_disconnect && m->ctrl_peer_length > 0)
    {
        uint8_t st[0x50];
        memset(st, 0, sizeof(st));
        icom_network_packet_build_header(st, sizeof(st), sizeof(st), 0, 0,
                                         MOCK_SERVER_ID, m->ctrl_client_id);
        icom_network_put_le32(st + 0x30, 0);
        st[0x40] = 0x01;                  /* disconnect flag */
        m->announce_disconnect = 0;
        mock_sendto(m->ctrl_fd, st, sizeof(st), 0,
                    (struct sockaddr *)&m->ctrl_peer, m->ctrl_peer_length);
    }
}

/* Read and discard whatever is ready, so the client sees no answers at all. */
static void mock_drain(struct mock_server *m, fd_set *r, uint8_t *buf,
                       size_t buf_size)
{
    int fds[3] = { m->ctrl_fd, m->civ_fd, m->audio_fd };
    int i;

    for (i = 0; i < 3; i++)
    {
        if (fds[i] >= 0 && FD_ISSET(fds[i], r))
        {
            mock_recvfrom(fds[i], buf, buf_size, 0, NULL, NULL);
            m->rx_packets++;
        }
    }
}

/* --- per-packet responders --- */

/* PROBE and READY are answered the same way on all three sockets. Returns
 * non-zero when the packet was one of them and has been answered. */
static int mock_reply_common_control(int fd, struct sockaddr_in *from,
                                     enum icom_network_packet_kind k,
                                     uint16_t type, uint32_t cli)
{
    if (k != ICOM_NETWORK_PACKET_KIND_CONTROL) { return 0; }

    switch (type)
    {
    case ICOM_NETWORK_CTL_PROBE:
        mock_send_control(fd, from, ICOM_NETWORK_CTL_PRESENT, cli);
        return 1;

    case ICOM_NETWORK_CTL_READY:
        mock_send_control(fd, from, ICOM_NETWORK_CTL_READY, cli);
        return 1;

    default:
        return 0;
    }
}

/* Turn a ping request into its reply, in place, as a radio does. */
static void mock_reply_ping(int fd, uint8_t *buf, int n,
                            struct sockaddr_in *from, socklen_t from_length,
                            uint32_t cli)
{
    buf[0x10] = 0x01;
    icom_network_put_be32(buf + ICOM_NETWORK_OFF_LOCAL_ID, MOCK_SERVER_ID);
    icom_network_put_be32(buf + ICOM_NETWORK_OFF_REMOTE_ID, cli);
    mock_sendto(fd, buf, n, 0, (struct sockaddr *)from, from_length);
}

static void mock_reply_login(struct mock_server *m, struct sockaddr_in *from,
                             socklen_t from_length, uint32_t cli)
{
    uint32_t error = m->login_error;
    uint8_t lr[0x60];
    memset(lr, 0, sizeof(lr));
    icom_network_packet_build_header(lr, sizeof(lr), 0x60, 0, 0,
                                     MOCK_SERVER_ID, cli);
    icom_network_put_be16(lr + 0x1a, 0x1234);
    icom_network_put_be32(lr + 0x1c, 0x9999); /* token */
    icom_network_put_le32(lr + 0x30, error);
    memcpy(lr + 0x40, "FTTH", 4);
    mock_ctrl_send(m, from, from_length, lr, sizeof(lr),
                   m->drop_login_replies > 0);
    m->ctrl_logged_in = (error == 0);

    if (m->drop_login_replies > 0) { m->drop_login_replies--; }
}

/* A token create is answered with the advertised radio list. */
static void mock_reply_capabilities(struct mock_server *m,
                                    struct sockaddr_in *from,
                                    socklen_t from_length, uint32_t cli)
{
    static const uint8_t mac[6] = { 0x00, 0x90, 0xc7, 0x15, 0xae, 0x02 };
    uint8_t cp[0x42 + 4 * 0x66];
    size_t cp_length = 0x42 + m->radio_count * 0x66;
    int i;

    memset(cp, 0, sizeof(cp));
    icom_network_packet_build_header(cp, sizeof(cp), cp_length, 0, 0,
                                     MOCK_SERVER_ID, cli);
    icom_network_put_be16(cp + 0x40, m->radio_count);

    for (i = 0; i < m->radio_count; i++)
    {
        uint8_t *r = cp + 0x42 + i * 0x66;

        /* MAC-mode identity, as an IC-7610 reports it */
        icom_network_put_le16(r + 0x07, ICOM_NETWORK_COMMONCAP_MAC);
        memcpy(r + 0x0a, mac, sizeof(mac));
        r[0x0f] = (uint8_t)i;
        strcpy((char *)r + 0x10, m->radios[i].name);
        strcpy((char *)r + 0x30, "ICOM_VAUDIO");
        icom_network_put_le16(r + 0x50, 0x073f); /* Ethernet */
        r[0x52] = m->radios[i].civ;
        icom_network_put_le16(r + 0x53, m->radios[i].rx_rate);
        icom_network_put_le16(r + 0x55, m->radios[i].tx_rate);
        icom_network_put_be32(r + 0x5a, 19200);
    }

    mock_ctrl_send(m, from, from_length, cp, cp_length,
                   m->drop_capabilities_replies > 0);

    if (m->drop_capabilities_replies > 0) { m->drop_capabilities_replies--; }
}

static void mock_reply_conninfo(struct mock_server *m, const uint8_t *buf, int n,
                                struct sockaddr_in *from,
                                socklen_t from_length, uint32_t cli)
{
    uint8_t stp[0x50];

    if (n >= (int)sizeof(m->connection_info))
    {
        memcpy(m->connection_info, buf, sizeof(m->connection_info));
        m->saw_connection_info = 1;
    }

    if (m->hold_connection_info_reply) { return; }

    memset(stp, 0, sizeof(stp));
    icom_network_packet_build_header(stp, sizeof(stp), 0x50, 0, 0,
                                     MOCK_SERVER_ID, cli);
    icom_network_put_le32(stp + 0x30, m->status_error); /* 0 = ok */
    icom_network_put_be16(stp + 0x42, m->civ_port);
    icom_network_put_be16(stp + 0x46, m->no_audio_port ? 0 : m->audio_port);
    mock_ctrl_send(m, from, from_length, stp, sizeof(stp), 0);
}

/* A packet of the previous client's CI-V stream (see civ_left_over). */
static void mock_civ_send_previous(struct mock_server *m,
                                   struct sockaddr_in *from,
                                   socklen_t from_length, uint16_t sequence,
                                   uint32_t to_id)
{
    uint8_t packet[64];
    int pl = icom_network_packet_build_civ(packet, sizeof(packet), mock_nak,
                                           sizeof(mock_nak), 0xc1, 0, sequence,
                                           MOCK_SERVER_ID, to_id);

    if (pl > 0)
    {
        mock_sendto(m->civ_fd, packet, pl, 0, (struct sockaddr *)from,
                    from_length);
    }
}

/* The CI-V stream opening. The radio flushes frames left undelivered by the
 * previous client as soon as a new stream opens; a stale NAK is the poisonous
 * variant, so a test can ask for one. */
static void mock_civ_stream_open(struct mock_server *m, struct sockaddr_in *from,
                                 socklen_t from_length, uint32_t cli)
{
    uint8_t packet[64];
    int pl, i;

    m->civ_peer = *from;
    m->civ_peer_length = from_length;
    m->civ_client_id = cli;

    if (m->civ_left_over > 0 && m->civ_left_over_after_open)
    {
        mock_civ_send_previous(m, from, from_length,
                               (uint16_t)m->civ_left_over, cli);
    }

    for (i = 0; i < 64; i++)
    {
        if (m->civ_previous_asked & ((uint64_t)1 << i))
        {
            mock_civ_send_previous(m, from, from_length, (uint16_t)i,
                                   MOCK_PREVIOUS_CLIENT_ID);
        }
    }

    m->civ_previous_asked = 0;

    if (!m->stale_nak) { return; }

    pl = icom_network_packet_build_civ(packet, sizeof(packet), mock_nak,
                                       sizeof(mock_nak), 0xc0, 0,
                                       m->civ_sequence++,
                                       MOCK_SERVER_ID, cli);

    if (pl > 0)
    {
        mock_sendto(m->civ_fd, packet, pl, 0, (struct sockaddr *)from,
                    from_length);
    }
}

static void mock_civ_retransmit(struct mock_server *m, const uint8_t *buf,
                                int n, struct sockaddr_in *from,
                                socklen_t from_length)
{
    int i, count = (n - ICOM_NETWORK_HEADER_LEN) / 4;

    m->civ_retransmit_requests++;

    for (i = 0; i < (count > 0 ? count : 1); i++)
    {
        uint16_t want = count > 0
                        ? icom_network_get_le16(buf + ICOM_NETWORK_HEADER_LEN + i * 4)
                        : icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        if (want < m->civ_left_over && m->civ_peer_length == 0)
        {
            m->civ_previous_asked |= (uint64_t)1 << (want & 63);
        }
        else if (want < m->civ_left_over)
        {
            mock_civ_send_previous(m, from, from_length, want,
                                   MOCK_PREVIOUS_CLIENT_ID);
        }
    }
}

static void mock_send_spectrum(struct mock_server *m, const uint8_t *spectrum,
                               size_t spectrum_length, struct sockaddr_in *from,
                               socklen_t from_length, uint32_t cli)
{
    uint8_t packet[ICOM_NETWORK_CIV_LEN + 1024];
    int pl = icom_network_packet_build_civ(packet, sizeof(packet), spectrum,
                                           spectrum_length, 0xc0, 0,
                                           m->civ_sequence++, MOCK_SERVER_ID, cli);

    if (pl > 0)
    {
        mock_sendto(m->civ_fd, packet, pl, 0, (struct sockaddr *)from,
                    from_length);
    }
}

/* Answer a CI-V command, optionally with an unsolicited spectrum frame before
 * or after it and/or a sequence jump, which a test can ask for. Only a frequency
 * read gets data; anything else gets a NAK, as from a radio that refuses it,
 * so the backend does not wait out its timeout on each command it sends. */
static void mock_reply_civ(struct mock_server *m, const uint8_t *buf, int n,
                           struct sockaddr_in *from, socklen_t from_length,
                           uint32_t cli)
{
    uint8_t frame[512];
    uint8_t line[1024];
    uint8_t packet[ICOM_NETWORK_CIV_LEN + sizeof(line)];
    struct icom_network_packet_civ civ;
    const uint8_t *reply = mock_nak;
    size_t reply_length = sizeof(mock_nak);
    const uint8_t *spectrum = mock_spectrum;
    size_t spectrum_length = sizeof(mock_spectrum);
    int pl;

    /* FE FE <to> <from> <cmd> ... FD */
    if (icom_network_packet_parse_civ(buf, (size_t)n, &civ) == RIG_OK
            && civ.payload_length > 5 && civ.data[4] == C_RD_FREQ)
    {
        reply = mock_freq_resp;
        reply_length = sizeof(mock_freq_resp);
    }

    if (m->civ_reply_length >= 6 && m->civ_reply_length <= (int)sizeof(frame))
    {
        /* FE FE E0 98 1A 00 <filler> FD */
        memset(frame, 0x41, sizeof(frame));
        memcpy(frame, "\xfe\xfe\xe0\x98\x1a\x00", 6);
        frame[m->civ_reply_length - 1] = 0xfd;
        reply = frame;
        reply_length = (size_t)m->civ_reply_length;
    }

    if (m->spectrum_length > (int)sizeof(mock_spectrum)
            && m->spectrum_length <= (int)sizeof(line))
    {
        /* FE FE E0 98 27 00 <filler> FD */
        memset(line, 0x41, sizeof(line));
        memcpy(line, mock_spectrum, 6);
        line[m->spectrum_length - 1] = 0xfd;
        spectrum = line;
        spectrum_length = (size_t)m->spectrum_length;
    }

    if (m->send_spectrum && !m->spectrum_after_reply)
    {
        mock_send_spectrum(m, spectrum, spectrum_length, from, from_length, cli);
    }

    if (m->civ_sequence_jump)
    {
        m->civ_sequence += (uint16_t)m->civ_sequence_jump;
        m->civ_sequence_jump = 0;
    }

    if (m->civ_foreign_before_reply)
    {
        m->civ_foreign_before_reply = 0;
        mock_civ_send_previous(m, from, from_length, m->civ_sequence,
                               MOCK_PREVIOUS_CLIENT_ID);
    }

    pl = icom_network_packet_build_civ(packet, sizeof(packet), reply,
                                       reply_length, 0xc1, 0,
                                       m->civ_sequence++, MOCK_SERVER_ID, cli);

    if (pl > 0)
    {
        mock_sendto(m->civ_fd, packet, pl, 0, (struct sockaddr *)from,
                    from_length);

        if (m->civ_duplicate_reply)
        {
            mock_sendto(m->civ_fd, packet, pl, 0, (struct sockaddr *)from,
                        from_length);
        }
    }

    if (m->send_spectrum && m->spectrum_after_reply)
    {
        mock_send_spectrum(m, spectrum, spectrum_length, from, from_length, cli);
    }

    m->saw_civ_cmd = 1;
}

/* The audio stream opens with the plain probe + ready handshake (no openclose);
 * the stream is live after i-am-ready, so emit one audio data packet. */
static void mock_send_audio(struct mock_server *m, struct sockaddr_in *from,
                            socklen_t from_length, uint32_t cli)
{
    uint8_t packet[64];
    uint16_t audio_sequence = m->audio_sequence++;
    int pl = icom_network_packet_build_audio(packet, sizeof(packet), mock_audio,
             sizeof(mock_audio), 0x0080,
             audio_sequence, audio_sequence,
             MOCK_SERVER_ID, cli);

    if (pl > 0)
    {
        mock_sendto(m->audio_fd, packet, pl, 0, (struct sockaddr *)from,
                    from_length);
    }
}

/* One scripted audio packet: `bytes` of 16-bit samples equal to its
 * sequence number. */
static void mock_send_audio_seq(struct mock_server *m, uint16_t sequence,
                                uint16_t bytes)
{
    uint8_t payload[1400];
    uint8_t packet[1500];
    int i, pl;

    if (bytes == 0) { bytes = 16; }

    if (bytes > sizeof(payload)) { bytes = sizeof(payload); }

    for (i = 0; i + 1 < bytes; i += 2)
    {
        payload[i] = (uint8_t)sequence;
        payload[i + 1] = (uint8_t)(sequence >> 8);
    }

    pl = icom_network_packet_build_audio(packet, sizeof(packet), payload, bytes,
                                         0x0080, sequence, sequence,
                                         MOCK_SERVER_ID, m->audio_client_id);

    if (pl > 0)
    {
        mock_sendto(m->audio_fd, packet, pl, 0,
                    (struct sockaddr *)&m->audio_peer, m->audio_peer_length);
    }
}

static void mock_send_audio_script(struct mock_server *m)
{
    int i;

    if (!m->audio_script_go || m->audio_peer_length == 0) { return; }

    for (i = 0; i < m->audio_script_count; i++)
    {
        mock_send_audio_seq(m, m->audio_script[i], m->audio_script_bytes[i]);
    }

    m->audio_script_go = 0;
}

/* A retransmit request on the audio socket: count it, and answer it when it
 * names the withheld packet. Single requests carry the sequence in the header;
 * multiple ones list little-endian pairs after it. */
static void mock_audio_retransmit(struct mock_server *m, const uint8_t *buf,
                                  int n)
{
    int i, count = (n - ICOM_NETWORK_HEADER_LEN) / 4;

    m->audio_retransmit_requests++;

    for (i = 0; i < (count > 0 ? count : 1); i++)
    {
        uint16_t want = count > 0
                        ? icom_network_get_le16(buf + ICOM_NETWORK_HEADER_LEN + i * 4)
                        : icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        if (m->audio_withheld >= 0 && want == (uint16_t)m->audio_withheld)
        {
            if (m->audio_withheld_ignore > 0)
            {
                m->audio_withheld_ignore--;
                continue;
            }

            mock_send_audio_seq(m, want, m->audio_withheld_bytes);
            m->audio_withheld = -1;
        }
    }
}

/* --- per-socket service --- */

static int mock_request_replay(int fd, const uint8_t *packet, uint32_t client,
                               struct sockaddr_in *peer, socklen_t peer_len)
{
    uint8_t request[ICOM_NETWORK_HEADER_LEN];
    uint16_t seq = icom_network_get_le16(packet + ICOM_NETWORK_OFF_SEQUENCE);
    int n = icom_network_packet_build_retransmit(request, sizeof(request),
            &seq, 1, MOCK_SERVER_ID, client);

    return n > 0 && mock_sendto(fd, request, n, 0, (struct sockaddr *)peer,
                                peer_len) == n;
}

static void mock_service_control(struct mock_server *m, uint8_t *buf, int n,
                                 struct sockaddr_in *from,
                                 socklen_t from_length)
{
    uint32_t cli = icom_network_get_be32(buf + ICOM_NETWORK_OFF_LOCAL_ID);
    enum icom_network_packet_kind k = icom_network_packet_classify(buf, n,
                                      ICOM_NETWORK_ROLE_CONTROL);
    uint16_t type = icom_network_get_le16(buf + ICOM_NETWORK_OFF_TYPE);

    m->ctrl_peer = *from;
    m->ctrl_peer_length = from_length;
    m->ctrl_client_id = cli;

    if (k == ICOM_NETWORK_PACKET_KIND_CONTROL
            && type == ICOM_NETWORK_CTL_DISCONNECT)
    {
        m->saw_ctrl_disconnect++;
        return;
    }

    if (k == ICOM_NETWORK_PACKET_KIND_RETRANSMIT)
    {
        mock_ctrl_retransmit(m, buf, n);
        return;
    }

    if (m->ctrl_ignore_resends
            && (k == ICOM_NETWORK_PACKET_KIND_LOGIN
                || k == ICOM_NETWORK_PACKET_KIND_TOKEN
                || k == ICOM_NETWORK_PACKET_KIND_CONNINFO)
            && mock_ctrl_resend_seen(m, buf))
    {
        return;
    }

    if (mock_reply_common_control(m->ctrl_fd, from, k, type, cli)) { return; }

    if (k == ICOM_NETWORK_PACKET_KIND_TOKEN
            && buf[ICOM_NETWORK_REQ_OFF_REQUEST_TYPE] == ICOM_NETWORK_TOKEN_REMOVE)
    {
        m->saw_token_remove++;

        if (m->request_token_remove_replay &&
                mock_request_replay(m->ctrl_fd, buf, cli, from, from_length))
        {
            m->request_token_remove_replay = 0;
        }

        return;
    }

    switch (k)
    {
    case ICOM_NETWORK_PACKET_KIND_LOGIN:
        mock_reply_login(m, from, from_length, cli);
        break;

    case ICOM_NETWORK_PACKET_KIND_TOKEN:
        mock_reply_capabilities(m, from, from_length, cli);
        break;

    case ICOM_NETWORK_PACKET_KIND_CONNINFO:
        mock_reply_conninfo(m, buf, n, from, from_length, cli);
        break;

    case ICOM_NETWORK_PACKET_KIND_PING:
        mock_reply_ping(m->ctrl_fd, buf, n, from, from_length, cli);
        break;

    default:
        break;
    }
}

static void mock_service_civ(struct mock_server *m, uint8_t *buf, int n,
                             struct sockaddr_in *from, socklen_t from_length)
{
    uint32_t cli = icom_network_get_be32(buf + ICOM_NETWORK_OFF_LOCAL_ID);
    enum icom_network_packet_kind k = icom_network_packet_classify(buf, n,
                                      ICOM_NETWORK_ROLE_CIV);
    uint16_t type = icom_network_get_le16(buf + ICOM_NETWORK_OFF_TYPE);

    if (m->civ_pings_only && k != ICOM_NETWORK_PACKET_KIND_PING) { return; }

    if (m->civ_left_over > 0 && !m->civ_left_over_after_open
            && k == ICOM_NETWORK_PACKET_KIND_CONTROL
            && type == ICOM_NETWORK_CTL_PROBE)
    {
        mock_civ_send_previous(m, from, from_length,
                               (uint16_t)m->civ_left_over, cli);
    }

    if (!mock_reply_common_control(m->civ_fd, from, k, type, cli))
    {
        switch (k)
        {
        case ICOM_NETWORK_PACKET_KIND_RETRANSMIT:
            mock_civ_retransmit(m, buf, n, from, from_length);
            break;

        case ICOM_NETWORK_PACKET_KIND_OPENCLOSE:
            if (buf[ICOM_NETWORK_REQ_OFF_REQUEST_TYPE] == 0x04)
            {
                mock_civ_stream_open(m, from, from_length, cli);
            }
            else if (buf[ICOM_NETWORK_REQ_OFF_REQUEST_TYPE] == 0
                     && n == (int)sizeof(m->civ_close))
            {
                if (m->request_civ_close_replay)
                {
                    memcpy(m->civ_close, buf, n);
                    if (mock_request_replay(m->civ_fd, buf, cli, from, from_length))
                    {
                        m->request_civ_close_replay = 0;
                    }
                }
                else if (memcmp(buf, m->civ_close, n) == 0)
                {
                    m->saw_civ_close_replay = 1;
                }
            }

            break;

        case ICOM_NETWORK_PACKET_KIND_CIV:
            mock_reply_civ(m, buf, n, from, from_length, cli);
            break;

        case ICOM_NETWORK_PACKET_KIND_PING:
            if (buf[0x10] == 0x01)
            {
                /* the client answering the ping request we sent */
                m->saw_ping_reply = 1;
            }
            else if (!m->civ_no_ping_reply)
            {
                mock_reply_ping(m->civ_fd, buf, n, from, from_length, cli);
            }

            break;

        default:
            break;
        }
    }

    /* A replay carries the sequence we asked for; the client only sends it
     * again in answer to a retransmit request. Checked whatever the kind, so
     * it must sit outside the dispatch above. */
    if (m->retransmit_sequence >= 0
            && icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE)
            == (uint16_t)m->retransmit_sequence
            && k != ICOM_NETWORK_PACKET_KIND_PING)
    {
        m->saw_retransmit_reply++;
    }

    if (k == ICOM_NETWORK_PACKET_KIND_CIV)
    {
        uint16_t sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        if (sequence < 8) { m->civ_frames_seen[sequence]++; }
    }

    if (k == ICOM_NETWORK_PACKET_KIND_CONTROL && type == ICOM_NETWORK_CTL_IDLE)
    {
        uint16_t sequence = icom_network_get_le16(buf + ICOM_NETWORK_OFF_SEQUENCE);

        if (sequence < 8) { m->civ_idles_seen[sequence]++; }
    }
}

static void mock_service_audio(struct mock_server *m, uint8_t *buf, int n,
                               struct sockaddr_in *from, socklen_t from_length)
{
    uint32_t cli = icom_network_get_be32(buf + ICOM_NETWORK_OFF_LOCAL_ID);
    enum icom_network_packet_kind k = icom_network_packet_classify(buf, n,
                                      ICOM_NETWORK_ROLE_AUDIO);
    uint16_t type = icom_network_get_le16(buf + ICOM_NETWORK_OFF_TYPE);

    m->audio_peer = *from;
    m->audio_peer_length = from_length;
    m->audio_client_id = cli;

    if (k == ICOM_NETWORK_PACKET_KIND_RETRANSMIT)
    {
        mock_audio_retransmit(m, buf, n);
        return;
    }

    if (k == ICOM_NETWORK_PACKET_KIND_AUDIO)
    {
        struct icom_network_packet_audio packet;

        if (icom_network_packet_parse_audio(buf, (size_t)n, &packet) == RIG_OK)
        {
            int idx = m->audio_tx_packets;

            if (idx >= 0 && idx < 8 && (size_t)n <= sizeof(m->tx_datagram[0]))
            {
                memcpy(m->tx_datagram[idx], buf, (size_t)n);
                m->tx_datagram_length[idx] = (size_t)n;
            }

            if (packet.send_sequence < 4
                    && packet.payload_length <= sizeof(m->tx_audio[0])
                    && !m->tx_audio_length[packet.send_sequence])
            {
                memcpy(m->tx_audio[packet.send_sequence], packet.data,
                       packet.payload_length);
                m->tx_audio_length[packet.send_sequence] = packet.payload_length;
            }

            if (idx >= 0 && idx < 16)
            {
                m->audio_tx_sequences[idx] = icom_network_get_le16(
                                                 buf + ICOM_NETWORK_OFF_SEQUENCE);
            }

            m->audio_tx_packets = idx + 1;
            m->audio_tx_bytes += (int)packet.payload_length;
        }

        return;
    }

    if (k == ICOM_NETWORK_PACKET_KIND_CONTROL && type == ICOM_NETWORK_CTL_IDLE)
    {
        m->audio_idle_sequence = icom_network_get_le16(
                                     buf + ICOM_NETWORK_OFF_SEQUENCE);
        m->audio_idle_count++;
        return;
    }

    /* The radio answers the audio stream's pings like any other. */
    if (k == ICOM_NETWORK_PACKET_KIND_PING && buf[0x10] == 0x00)
    {
        if (!m->audio_silent_rx)
        {
            mock_reply_ping(m->audio_fd, buf, n, from, from_length, cli);
        }

        return;
    }

    if (!mock_reply_common_control(m->audio_fd, from, k, type, cli))
    {
        return;
    }

    /* i-am-ready is also what makes the stream live */
    if (type == ICOM_NETWORK_CTL_READY && !m->audio_silent_rx)
    {
        mock_send_audio(m, from, from_length, cli);
    }
}

/* Receive one datagram, or return 0 when there is nothing usable. */
static int mock_recv(struct mock_server *m, int fd, uint8_t *buf,
                     size_t buf_size, struct sockaddr_in *from,
                     socklen_t *from_length)
{
    int n;

    *from_length = sizeof(*from);
    n = mock_recvfrom(fd, buf, buf_size, 0, (struct sockaddr *)from,
                      from_length);

    if (n > 0) { m->rx_packets++; }

    return n >= ICOM_NETWORK_HEADER_LEN ? n : 0;
}

static void *mock_run(void *arg)
{
    struct mock_server *m = arg;
    uint8_t buf[2048];

    while (!m->stop)
    {
        struct sockaddr_in from;
        socklen_t from_length;
        struct timeval tv;
        fd_set r;
        int maxfd = m->ctrl_fd;
        int n;

        if (m->close_civ && m->civ_fd >= 0)
        {
            socket_close(m->civ_fd);
            m->civ_fd = -1;
        }

        if (m->civ_fd > maxfd) { maxfd = m->civ_fd; }

        if (m->audio_fd > maxfd) { maxfd = m->audio_fd; }

        mock_send_unsolicited(m);
        mock_send_audio_script(m);

        FD_ZERO(&r);
        FD_SET(m->ctrl_fd, &r);

        if (m->civ_fd >= 0) { FD_SET(m->civ_fd, &r); }

        FD_SET(m->audio_fd, &r);
        tv.tv_sec = 0;
        tv.tv_usec = 20000;

        if (select(maxfd + 1, &r, NULL, NULL, &tv) <= 0) { continue; }

        if (m->go_silent)
        {
            mock_drain(m, &r, buf, sizeof(buf));
            continue;
        }

        if (FD_ISSET(m->ctrl_fd, &r))
        {
            n = mock_recv(m, m->ctrl_fd, buf, sizeof(buf), &from, &from_length);

            if (n > 0) { mock_service_control(m, buf, n, &from, from_length); }
        }

        if (m->civ_fd >= 0 && FD_ISSET(m->civ_fd, &r))
        {
            n = mock_recv(m, m->civ_fd, buf, sizeof(buf), &from, &from_length);

            /* a silent CI-V stream still reads what arrives, and answers none */
            if (n > 0 && !m->civ_silent)
            {
                mock_service_civ(m, buf, n, &from, from_length);
            }
        }

        if (FD_ISSET(m->audio_fd, &r))
        {
            n = mock_recv(m, m->audio_fd, buf, sizeof(buf), &from, &from_length);

            if (n > 0) { mock_service_audio(m, buf, n, &from, from_length); }
        }
    }

    return NULL;
}

/* Every rate the protocol can express, which is what an IC-7610 advertises. */

void mock_start(struct mock_server *m)
{
#ifdef __MINGW32__
    /* The mock opens its sockets before the library opens any of its own, so
     * on Windows it cannot rely on the library having started Winsock. */
    static int wsa_started;

    if (!wsa_started)
    {
        WSADATA wsadata;

        if (WSAStartup(MAKEWORD(2, 2), &wsadata) == 0) { wsa_started = 1; }
    }

#endif
    memset(m, 0, sizeof(*m));
    m->radio_count = 1;
    m->radios[0].name = "IC-7610";
    m->radios[0].civ = 0x98;
    m->radios[0].rx_rate = MOCK_ALL_RATES;
    m->radios[0].tx_rate = MOCK_ALL_RATES;
    m->retransmit_sequence = -1;   /* no replay expected unless a test asks */
    m->audio_withheld = -1;
    m->ctrl_sequence = 0;   /* the radio numbers its first reply 0 */
    m->civ_idle_ms = 50;
    m->ctrl_port  = bind_ephemeral(&m->ctrl_fd);
    m->civ_port   = bind_ephemeral(&m->civ_fd);
    m->audio_port = bind_ephemeral(&m->audio_fd);
    pthread_create(&m->thread, NULL, mock_run, m);
}

void mock_stop(struct mock_server *m)
{
    m->stop = 1;
    pthread_join(m->thread, NULL);
    socket_close(m->ctrl_fd);

    if (m->civ_fd >= 0) { socket_close(m->civ_fd); }

    socket_close(m->audio_fd);
}

void mock_request_audio_replay(struct mock_server *m, uint16_t sequence)
{
    for (int i = 0; i < 200 && m->ask_audio_retransmit; i++) { usleep(1000); }

    m->audio_retransmit_sequence = (int)sequence;
    m->audio_retransmit_last = 0;
    m->ask_audio_retransmit = 1;
}
