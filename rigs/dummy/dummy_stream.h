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

/* Streaming simulator for the dummy backend. */
/* Generates tone/silence or loops back TX→RX for testing. */

#ifndef HAMLIB_DUMMY_STREAM_H
#define HAMLIB_DUMMY_STREAM_H

#include <hamlib/rig.h>
#include <pthread.h>

/* Maximum concurrent streams per type */
#define DUMMY_MAX_STREAMS_PER_TYPE 4

/* Stream generator modes */
#define DUMMY_STREAM_TONE     0
#define DUMMY_STREAM_SILENCE  1
#define DUMMY_STREAM_LOOPBACK 2
#define DUMMY_STREAM_COUNTER  3

/* Per-stream state for the dummy backend */
/* Threading model: each stream has one worker thread that solely owns its
 * mutable scratch/accumulator fields (phase_acc, tx_consumed, conversion
 * buffers).  Cross-thread state is limited to `running` (atomic stop flag) and
 * state protected by the ring lock. A loopback RX thread resolves its TX
 * peer from the priv stream-state table under priv->stream_states_lock each
 * iteration.  No other field is written from more than one thread. */
struct dummy_stream_state
{
    struct rig_stream *stream;      /* Frontend stream handle */
    RIG *rig;                       /* Owning rig (for PTT keying) */
    pthread_t thread;               /* Generator / TX scheduler thread */
    int thread_started;             /* 1 after successful pthread_create */
    HAMLIB_ATOMIC int running;      /* Thread run flag */
    uint32_t phase_acc;             /* Phase accumulator for tone gen */
    uint32_t lcg;                   /* Fabricated codec-frame length PRNG
                                     * (deterministic; zero seed) */
    int mode;                       /* DUMMY_STREAM_TONE/SILENCE/LOOPBACK */
    float tone_freq;                /* Snapshot at stream open time */
    float tone_amp;                 /* Snapshot at stream open time */
    float iq_offset;                /* Snapshot at stream open time */
    long synth_gap;                 /* RX: inject one gap of N samples */
    int burst_ptt;                  /* TX: SOB/EOB keys PTT (from caps) */
    int tx_busy;                    /* Pacing or target in flight (ring lock) */
    int ptt_claimed;                /* TX: burst has a claim on shared PTT */
    uint64_t tx_consumed;           /* TX: frames consumed by the scheduler */

    /* Loopback channel/rate adaptation between the TX peer's native side
     * and this RX stream's native side, seam-free across frames (stateful
     * resampler). Re-created when the resolved peer's parameters change;
     * owned and touched only by the loopback thread, freed at close. */
    struct stream_conv *loop_conv;
    int lc_src_rate, lc_src_ch;
    int lc_dst_rate, lc_dst_ch;
};

/* Backend stream_open / stream_close hooks */
int dummy_stream_open(RIG *rig, struct rig_stream *stream);
int dummy_stream_close(RIG *rig, struct rig_stream *stream);
int dummy_stream_drain(RIG *rig, struct rig_stream *stream, int timeout_ms);

#endif /* HAMLIB_DUMMY_STREAM_H */
