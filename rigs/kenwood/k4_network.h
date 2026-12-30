/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef HAMLIB_K4_NETWORK_H
#define HAMLIB_K4_NETWORK_H

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <hamlib/rig.h>

#define K4_TX_FRAME_MS 20
#define K4_MAX_TX_BACKLOG_MS 500
#define K4_OPUS_BACKLOG_CAP (K4_MAX_TX_BACKLOG_MS / K4_TX_FRAME_MS)

/* Submitted and transmitted count TCP payload, including CAT and TLS.
 * Retries do not advance the first-send position. ACKs do not affect it. */
static inline int k4_tcp_unsent(uint64_t submitted, uint64_t transmitted,
                                uint64_t retransmitted, int *queued)
{
    if (transmitted < retransmitted) { return -RIG_EIO; }
    uint64_t sent = transmitted - retransmitted;
    if (sent > submitted) { return -RIG_EIO; }
    uint64_t pending = submitted - sent;
    *queued = pending > INT_MAX ? INT_MAX : (int)pending;
    return RIG_OK;
}

/* A short packet advances the 12 kHz wire clock by its actual duration,
 * but still has a full scheduling interval in which to be sent. */
static inline int64_t k4_tx_advance_clock(int64_t *next_ms, int64_t epoch_ms,
        uint64_t end_frame)
{
    int64_t deadline = *next_ms + K4_TX_FRAME_MS;
    *next_ms = epoch_ms + (int64_t)(end_frame / 12);
    return deadline;
}

struct k4_opus_backlog
{
    uint64_t packet_ends[K4_OPUS_BACKLOG_CAP];
    size_t count;
};

static inline void k4_opus_backlog_push(struct k4_opus_backlog *backlog,
                                        uint64_t end_byte)
{
    if (backlog->count >= K4_OPUS_BACKLOG_CAP)
    {
        memmove(backlog->packet_ends, backlog->packet_ends + 1,
                (K4_OPUS_BACKLOG_CAP - 1) * sizeof(backlog->packet_ends[0]));
        backlog->count = K4_OPUS_BACKLOG_CAP - 1;
    }

    backlog->packet_ends[backlog->count++] = end_byte;
}

/* A partially queued packet still represents a full frame. Wire positions
 * include intervening CAT traffic and any TLS record overhead. */
static inline int k4_opus_backlog_ms(struct k4_opus_backlog *backlog,
                                     uint64_t sent, size_t queued)
{
    if (backlog->count > K4_OPUS_BACKLOG_CAP)
    {
        backlog->count = K4_OPUS_BACKLOG_CAP;
    }

    uint64_t drained = sent >= queued ? sent - queued : 0;
    size_t retired = 0;

    while (retired < backlog->count && backlog->packet_ends[retired] <= drained)
    {
        ++retired;
    }

    if (retired)
    {
        backlog->count -= retired;
        memmove(backlog->packet_ends, backlog->packet_ends + retired,
                backlog->count * sizeof(backlog->packet_ends[0]));
    }

    return (int)backlog->count * K4_TX_FRAME_MS;
}

void k4_network_register(void);
#if defined(_WIN32) && defined(HAVE_K4_OPENSSL)
int k4_network_tcp_queued(uintptr_t socket, uint64_t submitted,
                          uint64_t *retransmitted, int *queued);
#endif
int k4_network_transaction(RIG *rig, const char *command, char *reply,
                           size_t reply_size);
int k4_network_query_fresh(RIG *rig, const char *command, char *reply,
                           size_t reply_size);
int k4_network_query_retained(RIG *rig, const char *command, char *reply,
                              size_t reply_size);
int k4_network_query_retained_until(RIG *rig, const char *command, char *reply,
                                    size_t reply_size, int64_t deadline);

#endif
