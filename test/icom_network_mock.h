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

/* In-process mock of an Icom network radio: three UDP sockets on ephemeral
 * ports plus a thread that answers the handshake, so the session and backend
 * layers can be exercised end to end without hardware. Shared by the session
 * and stream test binaries. */

#ifndef _ICOM_NETWORK_MOCK_H
#define _ICOM_NETWORK_MOCK_H 1

#include <stdint.h>
#include <pthread.h>
#include <hamlib/rig.h>
/* Socket headers come from stream_proto.h, which picks the right set for the
 * host; do not include them directly. */
#include "../src/stream_proto.h"
#include "network_proto.h"

#define MOCK_SERVER_ID 0xA1A2A3A4u

/* Every rate the protocol can express, which is what an IC-7610 advertises. */
#define MOCK_ALL_RATES 0x8b01

struct mock_server
{
    int ctrl_fd;
    int civ_fd;
    int audio_fd;
    uint16_t ctrl_port;
    uint16_t civ_port;
    uint16_t audio_port;
    pthread_t thread;
    HAMLIB_ATOMIC int stop;
    HAMLIB_ATOMIC int saw_civ_cmd;
    /* emit a spectrum frame before each response */
    HAMLIB_ATOMIC int send_spectrum;
    /* Make that frame this many bytes long instead of the canned one (0 =
     * canned), as a radio sends a whole scope line over the network. */
    HAMLIB_ATOMIC int spectrum_length;
    /* Send that frame after the response instead of before it. */
    HAMLIB_ATOMIC int spectrum_after_reply;
    HAMLIB_ATOMIC int stale_nak;      /* flush a stale NAK at CI-V stream-open */
    /* Advance the CI-V sequence by this much before the next response, to
     * simulate a burst of loss larger than the replay window. */
    HAMLIB_ATOMIC int civ_sequence_jump;

    /* Unsolicited traffic the radio can send that the client must answer.
     * The client address is captured from the CI-V stream-open packet. */
    struct sockaddr_in civ_peer;
    socklen_t civ_peer_length;
    uint32_t civ_client_id;
    /* The control socket has its own client address; unsolicited control
     * traffic must go there, not to the CI-V peer. */
    struct sockaddr_in ctrl_peer;
    socklen_t ctrl_peer_length;
    uint32_t ctrl_client_id;
    HAMLIB_ATOMIC int ask_retransmit;     /* send a retransmit request for below */
    HAMLIB_ATOMIC int retransmit_sequence;
    /* Above retransmit_sequence: ask for the whole run up to this one in a
     * single [first, last] entry, as the IC-7760 and IC-9700 do. */
    HAMLIB_ATOMIC int retransmit_last;
    HAMLIB_ATOMIC int saw_retransmit_reply;
    HAMLIB_ATOMIC int civ_frames_seen[8];  /* CI-V frames by sequence, 0-7 */
    HAMLIB_ATOMIC int civ_idles_seen[8];   /* idles by sequence, 0-7 */
    /* Report audio_port 0 in the status reply, as a radio with no audio
     * path would. Makes the backend's audio_start fail after stream_open
     * has already allocated its buffers. */
    HAMLIB_ATOMIC int no_audio_port;
    /* Go silent: keep the sockets bound but stop replying, as a radio that
     * lost power or fell off the network does. */
    HAMLIB_ATOMIC int go_silent;
    /* Send an unsolicited status with the disconnect flag, as a radio does
     * when another client takes the session. */
    HAMLIB_ATOMIC int announce_disconnect;
    HAMLIB_ATOMIC int ask_ping;           /* send a ping *request* (reply flag 0) */
    HAMLIB_ATOMIC int saw_ping_reply;
    /* Advertised radio list. Defaults to one IC-7610 offering every rate the
     * protocol can express, matching what real hardware reports. */
    int radio_count;
    struct
    {
        const char *name;
        uint8_t civ;
        uint16_t rx_rate, tx_rate;
    } radios[4];
    /* Copy of the connection-info request the client sent, so a test can check
     * which radio it selected and whether it asked for a TX audio path. */
    HAMLIB_ATOMIC int saw_connection_info;
    HAMLIB_ATOMIC int hold_connection_info_reply;
    /* Answer the connection-info request with this status error (0 = OK), as
     * a radio still holding another session's slot does. */
    HAMLIB_ATOMIC uint32_t status_error;
    /* Behave like the radio on the control socket: number the handshake
     * replies and idles as tracked packets, keep them for retransmission, and
     * answer retransmit requests. Off by default. */
    HAMLIB_ATOMIC int ctrl_tracked;
    uint16_t ctrl_sequence;
    int ctrl_logged_in;         /* login accepted: tracked idles may start */
    int64_t ctrl_last_idle_ms;
    struct
    {
        uint16_t sequence;
        uint16_t length;
        uint8_t data[0x42 + 4 * 0x66];
    } ctrl_sent[16];
    int ctrl_sent_head;
    HAMLIB_ATOMIC int ctrl_retransmit_requests;
    /* Lose this many capabilities replies on the way (they still consume a
     * sequence number, so the client sees a gap). */
    HAMLIB_ATOMIC int drop_capabilities_replies;
    /* The same for login replies: the first tracked packet, sequence 0. */
    HAMLIB_ATOMIC int drop_login_replies;
    HAMLIB_ATOMIC uint32_t login_error; /* login reply error, 0 = accepted */
    /* Ignore a login/token/connection-info request whose sequence was already
     * received, as the radio does with a resent packet. */
    HAMLIB_ATOMIC int ctrl_ignore_resends;
    uint16_t ctrl_seen[32];
    int ctrl_seen_count;
    /* Session clean-up seen on the control socket. */
    HAMLIB_ATOMIC int saw_token_remove;
    HAMLIB_ATOMIC int request_token_remove_replay;
    HAMLIB_ATOMIC int request_civ_close_replay;
    uint8_t civ_close[0x16];
    HAMLIB_ATOMIC int saw_civ_close_replay;
    HAMLIB_ATOMIC int saw_ctrl_disconnect;
    uint8_t connection_info[0x90];
    uint16_t civ_sequence;
    uint16_t audio_sequence;

    /* CI-V socket behaviour. Like the radio, the mock sends idles on the CI-V
     * socket every civ_idle_ms (default 50; 0 = none), numbered in the same
     * sequence as its CI-V frames, so a client that tracks only the frames
     * sees false gaps. */
    HAMLIB_ATOMIC int civ_idle_ms;
    int64_t civ_last_idle_ms;
    HAMLIB_ATOMIC int civ_retransmit_requests;  /* requests on the CI-V socket */
    /* Reply with a frame of this many bytes instead of the canned one
     * (0 = canned), to give the packet any total length. */
    HAMLIB_ATOMIC int civ_reply_length;
    /* Send each CI-V reply twice with the same sequence number. */
    HAMLIB_ATOMIC int civ_duplicate_reply;
    /* Send the previous client's packet (a NAK addressed to it) right before
     * the next CI-V reply, with the reply's number. */
    HAMLIB_ATOMIC int civ_foreign_before_reply;
    /* Act as a radio still holding the previous client's CI-V stream (0 =
     * off, at most 64): first send that stream's packet numbered civ_left_over, in answer
     * to each probe on the CI-V socket or, with civ_left_over_after_open, right
     * after the stream open. A retransmit request for a lower number gets that
     * stream's packet, addressed to the previous client, but not before the
     * stream is open: one asked for earlier is sent with the open. */
    HAMLIB_ATOMIC int civ_left_over;
    HAMLIB_ATOMIC int civ_left_over_after_open;
    uint64_t civ_previous_asked;
    /* Stop sending anything on the CI-V socket (idles, replies, ping replies)
     * while the control socket carries on, as a radio that stopped serving
     * the CI-V stream does. */
    HAMLIB_ATOMIC int civ_silent;
    /* Stop serving the CI-V stream, a reopen of it included, but go on
     * answering pings on its socket, as the IC-7760 and IC-9700 do with a
     * stream they have given up. */
    HAMLIB_ATOMIC int civ_pings_only;
    /* Never answer a ping on the CI-V socket. The client pings as soon as its
     * CI-V thread starts, so a reply is typically in flight while connect()
     * is still returning; a test that goes on to silence the stream cannot
     * recall it, and the packet would count as the socket being alive. Set
     * this before connecting when the CI-V stream must be provably quiet. */
    HAMLIB_ATOMIC int civ_no_ping_reply;
    /* Suppress unsolicited startup audio and audio ping replies, so a test can
     * keep an injected audio socket error active without an inbound packet
     * clearing it while still recording client TX audio packets. */
    HAMLIB_ATOMIC int audio_silent_rx;
    /* Close the CI-V socket, so the client's packets to it are refused. */
    HAMLIB_ATOMIC int close_civ;
    /* Datagrams received on any socket, silent or not. */
    HAMLIB_ATOMIC int rx_packets;
    HAMLIB_ATOMIC int audio_tx_bytes;
    HAMLIB_ATOMIC int audio_tx_packets;
    HAMLIB_ATOMIC int audio_tx_sequences[16];
    /* Full packets in arrival order, including replays. */
    uint8_t tx_datagram[8][ICOM_NETWORK_AUDIO_MAX_PAYLOAD + 0x18];
    size_t tx_datagram_length[8];
    HAMLIB_ATOMIC int audio_idle_count;
    HAMLIB_ATOMIC int audio_idle_sequence;
    HAMLIB_ATOMIC int ask_audio_retransmit;
    HAMLIB_ATOMIC int audio_retransmit_sequence;
    /* A higher sequence ends a range, a lower nonzero one requests a
     * separate packet in the same datagram. */
    HAMLIB_ATOMIC int audio_retransmit_last;

    /* First four client TX packets, indexed by their audio send sequence. */
    uint8_t tx_audio[4][ICOM_NETWORK_AUDIO_MAX_PAYLOAD];
    HAMLIB_ATOMIC size_t tx_audio_length[4];

    /* Scripted audio. Setting audio_script_go sends audio_script_count data
     * packets, in the order listed, with the sequence numbers in audio_script;
     * each payload is audio_script_bytes[i] bytes (0 = 16) of 16-bit samples
     * whose value is that packet's sequence number, so a test can see order,
     * duplicates and gaps in what comes out. The flag clears once sent. */
    uint16_t audio_script[256];
    uint16_t audio_script_bytes[256];
    HAMLIB_ATOMIC int audio_script_count;
    HAMLIB_ATOMIC int audio_script_go;
    /* One sequence number held back: sent only in answer to a retransmit
     * request for it (-1 = none). audio_withheld_bytes as in the script. */
    HAMLIB_ATOMIC int audio_withheld;
    uint16_t audio_withheld_bytes;
    /* Requests for the withheld packet to ignore before answering one, as if
     * the first resends were lost on the way. */
    HAMLIB_ATOMIC int audio_withheld_ignore;
    HAMLIB_ATOMIC int audio_retransmit_requests;  /* requests on audio socket */
    struct sockaddr_in audio_peer;
    socklen_t audio_peer_length;
    uint32_t audio_client_id;
};

/* Canned CI-V and audio payloads the mock replies with. Sizes are spelled out
 * because the tests take sizeof() on them. */
extern const uint8_t mock_freq_resp[11];
extern const uint8_t mock_spectrum[11];
extern const uint8_t mock_audio[16];

uint16_t bind_ephemeral(int *out_fd);
void mock_start(struct mock_server *m);
void mock_stop(struct mock_server *m);
void mock_request_audio_replay(struct mock_server *m, uint16_t sequence);

#endif /* _ICOM_NETWORK_MOCK_H */
