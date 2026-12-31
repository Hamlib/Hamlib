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

/* Internal header for the Hamlib streaming subsystem. */
/* Not part of the public API — used by stream.c, backends, and unit tests. */

#ifndef HAMLIB_STREAM_H
#define HAMLIB_STREAM_H

#include <hamlib/rig.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/types.h>          /* ssize_t */

#include "stream_ringbuf.h"
#include "stream_anchor.h"
#include "stream_account.h"

/* HAMLIB_ATOMIC is defined in hamlib/rig.h */


/* Default ring buffer capacities */
#define RIG_STREAM_AUDIO_BUF_DEFAULT  (64 * 1024)   /* 64 KB for audio */
#define RIG_STREAM_IQ_BUF_DEFAULT     (4 * 1024 * 1024)  /* 4 MB for I/Q */

/* Default audio ring capacity as a duration at the configured rate/format */
#define RIG_STREAM_AUDIO_BUF_DEFAULT_MS 250

/* Time anchor / TX target ring depth (drop-oldest) */
#define RIG_STREAM_ANCHOR_DEPTH 16
#define RIG_STREAM_TX_TARGET_DEPTH 16

/* Write-status event FIFO depth (drop-oldest on overflow) */
#define RIG_STREAM_WRITE_EVENT_DEPTH 16

/* Built-in staleness watchdog thresholds (ms) */
#define RIG_STREAM_STALE_COARSE_DEFAULT_MS     1000
#define RIG_STREAM_STALE_INVALIDATE_DEFAULT_MS 5000


/* A scheduled timed-TX burst boundary.
 * sample_index : burst start in the ring-buffer producer domain.
 * seconds/picoseconds : UTC instant to transmit at (valid when TX_TIMED set).
 * flags : RIG_STREAM_TIME_FLAG_TX_TIMED | SOB | EOB. */
struct rig_stream_tx_target
{
    uint64_t sample_index;
    int64_t  seconds;
    uint64_t picoseconds;
    uint8_t  flags;
};


/* Full stream handle (opaque to applications via rig_stream_t). */
struct rig_stream
{
    int id;                         /* Stream ID (unique per type per rig) */
    rig_stream_type_t type;
    struct rig_stream_config config;
    int conversions;                /* RIG_STREAM_CONV_* stages active on this
                                     * stream; 0 = native. Set at open, constant
                                     * for the stream's lifetime. */
    struct rig_stream_config backend_config; /* What the BACKEND produces or
                                     * consumes: the native source selected at
                                     * open. Equal to config on a native
                                     * stream. Backends must read their
                                     * format/rate/channels from here, never
                                     * from config (the client's request). */
    struct stream_conv *conv;       /* Conversion pipeline between the backend
                                     * and the ring, NULL on a native stream.
                                     * The ring always holds the CONSUMER's
                                     * format: requested for RX, native for TX. */
    /* Protected by ringbuf.lock. Ownership serializes application operations
     * across ring waits. The consumer can refill the ring between operations
     * on the converter or while the owner waits for the backend. */
    int pcm_busy;
    int conv_sealed;                /* Refill must finish the current burst */
    int tx_draining;
    uint64_t drained_segments;      /* Identifies the segment joined by a drain */
    struct rig_stream_ringbuf ringbuf;
    HAMLIB_ATOMIC int active;          /* 1 = running, 0 = closed */
    HAMLIB_ATOMIC int paused;          /* 1 = backend I/O stopped */
    HAMLIB_ATOMIC int muted;           /* 1 = TX writes discarded, RX reads
                                          return silence (both API and backend
                                          hook paths) */
    vfo_t vfo;                      /* VFO this stream is associated with */
    freq_t center_freq;             /* RF center of the I/Q window (Hz), set by
                                       panadapter-driven backends under
                                       ringbuf.lock. 0 = unset, frontend then
                                       reports the VFO frequency. */
    struct rig_stream_metadata
        last_metadata;  /* Latest metadata: sent on a producing stream (change
                     * detection), or ingested from the wire on a netrigctl
                     * consumer stream */
    void *backend_priv;             /* Backend-specific per-stream state */
    /* Optional backend pre-write gate for ring-buffered TX streams.
     * Runs outside the ring lock after admission checks, before any
     * input is converted or queued. PCM ownership serializes writers. */
    int (*tx_write_prepare)(struct rig_stream *stream, int timeout_ms,
                            const struct rig_stream_write_info *info);
    /* Wait for a daemon's TX backlog without ending the UDP producer's burst. */
    int (*tx_drain_passive)(RIG *rig, struct rig_stream *stream, int timeout_ms);
    /* Optional cooperative cancellation callback invoked with
     * stream->ringbuf.lock held at most once on the first terminal transition
     * (closing in stream_teardown() or failed in stream_mark_failed()), before
     * waiters are woken and before backend stream_close() runs. Must be
     * non-blocking and must not wait on backend I/O, join threads, or acquire
     * any lock that can nest around ringbuf.lock. */
    void (*cancel)(struct rig_stream *stream);
    HAMLIB_ATOMIC int
    gap_count;        /* Radio-side packet gaps detected by backend */

    /* Loss accounting (all protected by ringbuf.lock).
     * The producer sample-index domain counts radio-emitted samples:
     * bytes written to the ring buffer plus index holes inserted by
     * stream_skip_samples() for losses that never produced bytes. */
    int frame_bytes;                /* Bytes per frame (sample x channels);
                                     * 0 = unknown (compressed formats) */
    int is_codec;                   /* 1 = codec-frame stream: the ring holds
                                     * length-prefixed codec-frame records
                                     * (see STREAM_CODEC_REC_HDR_SIZE), never
                                     * raw sample bytes */
    uint64_t codec_pos;             /* Codec producer position in decoded
                                     * samples: sum of frame durations plus
                                     * gap skips (single producer; updated
                                     * with the ring) */
    uint64_t codec_frames;          /* Whole codec frames produced through
                                     * the ring (protected by ringbuf.lock) */
    int max_payload;                /* Effective frame-aligned sender payload
                                     * budget (bytes), from config.mtu */
    uint64_t caps_flags;            /* RIG_STREAM_CAP_* from the caps entry */
    int tx_horizon_ms;              /* Max timed-TX lead time (0 = none) */
    uint64_t skipped_samples;       /* Index holes inserted by skip/mark_gap */
    uint64_t next_expected;         /* Consumer position for drop detection */
    uint64_t skip_samples_unread;   /* Sized skips since the last consume */
    uint8_t  pending_drop_flags;    /* RIG_STREAM_DROP_* since last consume */
    uint32_t gaps_unknown;          /* Gap events with unknown size */
    uint32_t remote_overruns;       /* Overruns reported by a remote server */
    uint32_t remote_underruns;      /* Underruns reported by a remote server */
    uint32_t link_loss;             /* Network client: app-link UDP loss events */
    uint32_t tx_late;               /* Timed TX bursts that missed their slot */
    uint32_t write_events_dropped;     /* Write-status events dropped on overflow */
    uint64_t dropped_samples_gap;      /* Per-cause dropped-sample totals */
    uint64_t dropped_samples_overrun;
    uint64_t dropped_samples_link;
    uint64_t concealed_samples_gap;    /* Losses replaced with silence by */
    uint64_t concealed_samples_overrun; /* stream_fill_gap(), per cause */
    uint32_t backend_overruns;      /* Backend receive-queue overflows
                                     * (local, reported via stream_fill_gap()
                                     * or STREAM_DROP_LOCAL_OVERRUN) */
    uint32_t fail_reason;           /* RIG_COMM_REASON_* recorded by
                                     * stream_mark_failed() (first wins) */

    /* Time anchors (protected by ringbuf.lock) */
    struct rig_stream_time_anchor anchors[RIG_STREAM_ANCHOR_DEPTH];
    int anchor_head;                /* Next write slot */
    int anchor_count;               /* Valid entries (<= depth) */
    unsigned int stale_coarse_ms;       /* Effective watchdog thresholds, */
    unsigned int stale_invalidate_ms;   /* resolved at stream open */

    /* TX burst targets, FIFO (protected by ringbuf.lock). */
    struct rig_stream_tx_target tx_targets[RIG_STREAM_TX_TARGET_DEPTH];
    int tx_target_head;             /* Next write slot */
    int tx_target_count;            /* Valid entries (<= depth) */
    int tx_burst_open;              /* A muted EOB can end an audible burst */
    int tx_eob_pending;             /* A short final write may end via drain */
    int unbound_tx_targets;         /* FIFO suffix awaiting a sealed resampler's final index */

    /* Write-status event FIFO (TX streams; protected by ringbuf.lock).
     * Bounded, drop-oldest; consumers block on write_event_available. */
    struct rig_stream_write_status write_events[RIG_STREAM_WRITE_EVENT_DEPTH];
    int write_event_head;           /* Next write slot */
    int write_event_count;          /* Valid entries (<= depth) */
    pthread_cond_t write_event_available;  /* Signalled on push / close */
    int write_event_closing;        /* 1 = stream closing; wake waiters */

    /* Close rendezvous (protected by ringbuf.lock). A close marks the stream
     * closing, wakes blocked rig_stream_read()/wait_write_status() callers,
     * and waits on quiesced until blocked_waiters reaches 0 before destroying
     * the ring/condvars and freeing the stream. */
    RIG *rig;                       /* Owning rig, for the backend close hook */
    int blocked_waiters;            /* Threads inside a blocking read/wait call */
    pthread_cond_t quiesced;        /* Signalled when a blocked caller exits */

    /* In-flight public-API-call count, guarded by rig_stream_state.stream_mutex
     * (NOT ringbuf.lock, which close destroys). Each rig_stream_* call
     * increments this under stream_mutex after confirming the stream is still
     * registered; close removes the stream from the registry, then waits on
     * rig_stream_state.stream_idle for in_use to reach 0 before teardown, so a
     * call in progress can never touch freed memory. */
    int in_use;
};


/* The callbacks that serve a rig's streams, with the signatures and the
 * meaning of their rig_caps.stream_* namesakes. */
struct rig_stream_ops
{
    int (*stream_open)(RIG *rig, struct rig_stream *stream);
    int (*stream_close)(RIG *rig, struct rig_stream *stream);
    int (*stream_read)(RIG *rig, struct rig_stream *stream,
                       void *buffer, size_t buffer_size,
                       size_t *bytes_read, int timeout_ms,
                       struct rig_stream_read_info *info);
    int (*stream_write)(RIG *rig, struct rig_stream *stream,
                        const void *buffer, size_t buffer_size,
                        size_t *bytes_written, int timeout_ms,
                        const struct rig_stream_write_info *info);
    int (*stream_drain)(RIG *rig, struct rig_stream *stream, int timeout_ms);
    int (*stream_pause)(RIG *rig, struct rig_stream *stream);
    int (*stream_resume)(RIG *rig, struct rig_stream *stream);
    int (*stream_apply_metadata)(RIG *rig, struct rig_stream *stream,
                                 const struct rig_stream_metadata *meta);
    int (*stream_hardware_time)(RIG *rig, struct rig_stream *stream,
                                struct rig_stream_time_anchor *now);
};


/* Per-rig streaming state (pointed to by rig_state.stream_state). */
struct rig_stream_state
{
    struct rig_stream *streams[RIG_STREAM_TYPE_COUNT][HAMLIB_MAX_STREAMS];
    pthread_mutex_t stream_mutex;
    pthread_cond_t stream_idle;     /* Signalled when a stream's in_use hits 0 */
    int stream_next_id[RIG_STREAM_TYPE_COUNT];

    /* App-visible caps derived from the backend's native declaration:
     * classic fields widened to the effective set, native_* filled in.
     * Built lazily under stream_mutex on first caps query and rebuilt if
     * the backend swaps its stream_caps pointer (netrigctl assigns it at
     * open). derived_src remembers the source array of the current build. */
    struct rig_stream_caps derived_caps[HAMLIB_MAX_STREAM_CAPS];
    const struct rig_stream_caps *derived_src;

    /* Session caps published by the backend (see stream_set_session_caps),
     * used as the derivation input in place of the model declaration.
     * Allocated on first use and owned here; NULL means derive from
     * rig->caps->stream_caps. */
    struct rig_stream_caps *session_caps;

    /* Callbacks of a stream source that stands in for a driver without
     * streams, used in place of the model's. NULL (the default): the model's.
     * Set before rig_open() returns and constant from then on. */
    const struct rig_stream_ops *fallback_ops;
    void *fallback_priv;            /* That source's own data for the session;
                                     * released with free() in the cleanup */
};


/* Allocate and initialize stream state. Returns 0 on success, -1 on failure. */
int rig_stream_state_init(struct rig_stream_state **state);

/* Free stream state and close any open streams. */
void rig_stream_state_cleanup(struct rig_stream_state *state);

/* The callbacks of this rig's fallback source; NULL when it has none, as
 * every model with streams of its own and every rig that is not open. */
const struct rig_stream_ops *stream_fallback_ops(RIG *rig);

/* The callback `op` that serves this rig's streams: the fallback source's when
 * the rig has one, else the model's. Everything that calls or tests a stream
 * callback asks here, never rig->caps alone. Evaluates `rig` twice. */
#define STREAM_OP(rig, op) \
    (stream_fallback_ops(rig) ? stream_fallback_ops(rig)->op : (rig)->caps->op)

/* Publish the capabilities this session can actually serve, replacing the
 * model declaration as the input rig_stream_caps_at() derives from. A backend
 * whose transport negotiates one geometry per connection -- one codec, one
 * rate, one channel count for as long as the rig is open -- calls this from
 * rig_open once the negotiation is known, so an application can discover what
 * it may open before it opens anything.
 *
 * rig->caps is shared by every rig of the model and is what dump_caps reports;
 * a backend must never write to it. Entries are copied here, so the caller may
 * build them on the stack. Passing NULL (or count 0) restores the model
 * declaration. Returns RIG_OK, or -RIG_EINVAL/-RIG_ENOMEM. */
int stream_set_session_caps(RIG *rig, const struct rig_stream_caps *caps,
                            int count);

enum stream_tx_wait_result
{
    STREAM_TX_DATA,
    STREAM_TX_TARGET,
    STREAM_TX_PAUSED,
    STREAM_TX_STOPPED,
    STREAM_TX_TIMEOUT
};

/* Caller holds ringbuf.lock and requests min_bytes > 0. Nothing is consumed.
 * With check_targets set, any bound target takes priority over data, even
 * before its sample index is reached. Pop the next target and clear
 * check_targets while holding it. Negative timeouts wait indefinitely,
 * zero polls without counting underruns, and positive values are in ms. */
enum stream_tx_wait_result stream_tx_wait_locked(struct rig_stream *stream,
        size_t min_bytes, int check_targets, int timeout_ms);

/* Wait for the ring and optional worker status under ringbuf.lock.
 * The worker sets -RIG_ETIMEOUT while it owns a dequeued frame, then RIG_OK
 * on completion or a delivery error. NULL waits for the ring alone. */
int stream_drain_ring(struct rig_stream *stream, int timeout_ms,
                      const int *dispatch_status);

/* rigctld's TCP drain request has no ordered end marker for its UDP samples. */
int stream_drain_passive(RIG *rig, rig_stream_t *stream, int timeout_ms);

/* Backend-facing producer write: applies the stream's conversion pipeline
 * (native -> requested, when one is active) and writes into the ring
 * buffer. Backends call this instead of stream_ringbuf_write() so a
 * converted stream keeps producing in its native format. Returns the
 * number of BACKEND-side bytes accepted. */
size_t stream_backend_write(struct rig_stream *stream, const void *buf,
                            size_t bytes);

/* Map a backend-domain per-channel sample count into the ring (consumer)
 * domain: scales by the rate ratio when RX rate conversion is active,
 * identity otherwise. Used for anchors and loss accounting pushed by the
 * backend. */
uint64_t stream_scale_backend_samples(const struct rig_stream *stream,
                                      uint64_t samples);

/* Codec-frame ring record: every entry in a codec stream's ring is one
 * serialized header immediately followed by its payload (one codec frame).
 * Header layout, native byte order (in-process only, never on the wire):
 *   u16 payload_len | u16 duration_samples | u64 start_index
 * Records are written atomically (all or nothing), so a non-empty codec
 * ring always begins with a whole record. */
#define STREAM_CODEC_REC_HDR_SIZE 12

/* RX producer write for codec streams: enqueue ONE codec frame with its
 * decoded duration (0 = unknown). The frame's start index accumulates
 * automatically from prior durations and gap skips. Never blocks: on a
 * full ring the NEWEST frame is dropped (overrun and dropped-sample
 * accounting applied) and 0 is returned. Returns len on success,
 * 0 on drop, or a negative error (oversize frame, raw stream). */
ssize_t stream_backend_write_frame(struct rig_stream *stream,
                                   const void *buf, size_t len,
                                   uint32_t duration_samples);

/* Same, but with an explicit start index (a relaying producer that knows
 * the absolute position — e.g. the netrigctl client stamping the wire
 * timestamp). Advances the accumulated position to
 * start_index + duration_samples. */
ssize_t stream_backend_write_frame_indexed(struct rig_stream *stream,
                                           const void *buf, size_t len,
                                           uint32_t duration_samples,
                                           uint64_t start_index);

/* TX consumer read for codec streams: dequeue ONE whole codec frame
 * (blocking up to timeout_ms). Returns RIG_OK with *len/duration/index
 * filled, -RIG_ETIMEOUT when nothing arrived, -RIG_EINVAL when cap is
 * too small for the next frame (nothing consumed) or on a raw stream. */
int stream_backend_read_frame(struct rig_stream *stream, void *buf,
                              size_t cap, size_t *len,
                              uint32_t *duration_samples,
                              uint64_t *start_index, int timeout_ms);

/* The RIG_RESAMPLE_* quality for new conversion pipelines on this rig,
 * from the stream_resample_quality conf token (built-in default when
 * unset). Backends creating their own stream_conv pipelines should use
 * this too. */
int stream_resample_quality(RIG *rig);

/* Compare two metadata structs, ignoring sample_index.
 * Returns 1 if any data field differs, 0 if identical. */
int stream_metadata_changed(const struct rig_stream_metadata *a,
                            const struct rig_stream_metadata *b);


/* --- Loss accounting (backend- and client-facing) --- */

/* Account a loss of dropped_samples samples (0 = size unknown) at the current
 * producer position, attributed to drop_flag (RIG_STREAM_DROP_GAP, _OVERRUN
 * for remote-replayed overruns, or _LINK). Sized losses advance the
 * sample-index domain without writing bytes, so they surface through the
 * same dropped_samples path as a local ring overrun. */
void stream_skip_samples(struct rig_stream *stream, uint64_t dropped_samples,
                         uint8_t drop_flag);

/* Internal drop_flag for stream_skip_samples(): a LOCAL overrun upstream of
 * the ring (a backend receive queue that overflowed). Reported to the reader
 * as RIG_STREAM_DROP_OVERRUN and counted in the local overrun statistics,
 * unlike a bare RIG_STREAM_DROP_OVERRUN, which is a remote-replayed overrun.
 * Never appears in rig_stream_read_info.drop_flags itself. */
#define STREAM_DROP_LOCAL_OVERRUN 0x80

/* Backend-facing: conceal a loss of native_samples samples (backend-native
 * sample domain) by writing silence into the stream, so playback stays
 * continuous and the sample index has no hole. cause is RIG_STREAM_DROP_GAP
 * (radio/network loss) or RIG_STREAM_DROP_OVERRUN (a local backend queue
 * overflow). The next read reports cause | RIG_STREAM_DROP_CONCEALED and the
 * concealed_samples_* statistic counts the fill; dropped_samples does not.
 *
 * Silence is written in the backend's native format through the conversion
 * pipeline, so it is format-correct (0x80 for unsigned 8-bit). At most one
 * second is filled; any remainder is reported as a sized index hole, exactly
 * like rig_stream_mark_gap(). native_samples == 0 (size unknown) fills
 * nothing and reports an unsized loss.
 *
 * Call it BEFORE writing the post-loss data, and push a DISCONTINUITY time
 * anchor afterwards. For I/Q, prefer rig_stream_mark_gap(): invented samples
 * corrupt phase. Returns RIG_OK, or -RIG_EINVAL (bad cause, codec stream). */
int stream_fill_gap(struct rig_stream *stream, uint64_t native_samples,
                    uint8_t cause);

/* Backend- and client-facing: the stream's source is gone for good (the
 * radio session died, the server reported a failure). Records reason
 * (RIG_COMM_REASON_*; the first call wins), and wakes every blocked reader,
 * writer and write-status waiter. Afterwards reads return the data already
 * buffered and then -RIG_EIO; writes and rig_stream_wait_write_status()
 * return -RIG_EIO. A deliberate close still reports -RIG_ENAVAIL. */
void stream_mark_failed(struct rig_stream *stream, unsigned int reason);

/* 1 once stream_mark_failed() has been called (takes ringbuf.lock). */
int stream_is_failed(struct rig_stream *stream);

/* Producer index of the oldest readable byte; caller holds ringbuf.lock. */
uint64_t stream_first_readable_index_locked(struct rig_stream *stream);

/* Initialize / destroy the write-status event and close-rendezvous condvars
 * (clock matched to the ringbuf). rig_stream_open()/close() call these;
 * white-box tests that build a bare struct rig_stream (after stream_ringbuf_init) must
 * init them before waiting. */
void stream_write_event_init(struct rig_stream *stream);
void stream_write_event_destroy(struct rig_stream *stream);

/* Record a write-status event: bump the matching stat counter, push onto the
 * per-stream FIFO (drop-oldest on overflow, counting write_events_dropped), and
 * wake a blocked rig_stream_wait_write_status(). Takes ringbuf.lock.
 * remote != 0 marks the event as occurring on the remote radio and routes it
 * to the remote_* stat counters. */
void stream_record_write_status(struct rig_stream *stream,
                                const struct rig_stream_write_status *ev,
                                int remote);


#endif /* HAMLIB_STREAM_H */
