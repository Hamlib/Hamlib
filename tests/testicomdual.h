/* Four-register Icom CI-V peer. SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef TESTICOMDUAL_H
#define TESTICOMDUAL_H

#include <stdatomic.h>

enum dual_fault
{
    DUAL_NORMAL,
    DUAL_BAD_BAND,
    DUAL_REFUSE_MODE,
    DUAL_REFUSE_MAIN,
    DUAL_REFUSE_FREQ,
    DUAL_SHORT_TX_FREQ,
    DUAL_REFUSE_TX_FREQ
};

struct dual_peer
{
    int fd;
    int legacy;
    /* The client observes the panel and injects faults between replies. */
    atomic_int band;
    atomic_int letter[2];
    atomic_int memory;
    atomic_int fault;
    atomic_int band_queries;
    atomic_int band_selections;
    atomic_int letter_selections;
    atomic_int exchanges;
    atomic_int voice_on_b;
    atomic_int freq_reads;
    atomic_int invalid_target;
};

void *run_dual_peer(void *arg);

#endif
