/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef HAMLIB_STREAM_TX_LEAD_H
#define HAMLIB_STREAM_TX_LEAD_H

#include <stdint.h>

/* Native sample positions estimate delivery usefulness, not receiver occupancy. */
struct stream_tx_lead
{
    int lead_ms;
    int started;
    int64_t epoch_ms;
    uint64_t frames;
    int first_admitted;
    int64_t onset_lower_bound_ms;
};

static inline int64_t stream_tx_lead_deadline(const struct stream_tx_lead *p,
        uint32_t rate, uint64_t first_frame)
{
    if (p->lead_ms <= 0 || rate == 0) { return 0; }
    if (!p->first_admitted) { return p->epoch_ms + 40; }
    return p->onset_lower_bound_ms + (int64_t)(first_frame / rate) * 1000
           + (int64_t)(first_frame % rate) * 1000 / rate;
}

/* The pre-send timestamp cannot assume network transit or receiver startup. */
static inline void stream_tx_lead_admitted(struct stream_tx_lead *p,
        int64_t attempt_ms)
{
    if (!p->first_admitted)
    {
        p->first_admitted = 1;
        p->onset_lower_bound_ms = attempt_ms;
    }
}

/* Eligibility keeps the original epoch; expiry uses the first dependent sample. */
static inline int64_t stream_tx_lead_wait_range(struct stream_tx_lead *p,
        int64_t now_ms, uint32_t rate, uint64_t first_frame, uint64_t end_frames)
{
    if (p->lead_ms <= 0 || rate == 0) { return 0; }
    if (!p->started)
    {
        p->started = 1;
        p->epoch_ms = now_ms;
    }
    if (now_ms >= stream_tx_lead_deadline(p, rate, first_frame)) { return -1; }
    int64_t end = (int64_t)(end_frames / rate) * 1000
                  + ((int64_t)(end_frames % rate) * 1000 + rate - 1) / rate;
    int64_t wait = end - p->lead_ms - (now_ms - p->epoch_ms);
    return wait > 0 ? wait : 0;
}

/* Return -1 for expired audio, 0 when eligible, or milliseconds until eligible. */
static inline int64_t stream_tx_lead_wait(struct stream_tx_lead *p,
        int64_t now_ms, uint32_t rate, uint64_t frames)
{
    return stream_tx_lead_wait_range(p, now_ms, rate, p->frames,
                                    p->frames + frames);
}

#endif
