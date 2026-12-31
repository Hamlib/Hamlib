/* Four-register Icom CI-V peer. SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef TESTICOMDUAL_H
#define TESTICOMDUAL_H

#include <stdatomic.h>

enum dual_fault
{
    DUAL_NORMAL,
    DUAL_BAD_BAND,
    DUAL_BAD_SAT,
    DUAL_TUNING,
    DUAL_DIAL_STEP,
    DUAL_KEY_AFTER_FREQ,
    DUAL_KEY_ON_SEND,
    DUAL_BAD_PTT_AFTER_SEND,
    DUAL_DROP_SEND_ACK,
    DUAL_BAD_SECOND_ACK,
    DUAL_TOGGLE_AT_WRITE,
    DUAL_SWITCH_AT_MODE,
    DUAL_IGNORE_DSP,
    DUAL_SWITCH_AFTER_MAIN,
    DUAL_DUPLEX,
    DUAL_REFUSE_MODE_WRITE,
    DUAL_DROP_FREQ_ACK,
    DUAL_DROP_MODE_ACK,
    DUAL_DROP_SPLIT_ACK,
    DUAL_DROP_SPLIT_OFF_ACK,
    DUAL_REFUSE_MODE,
    DUAL_REFUSE_MAIN,
    DUAL_DUALWATCH_OFF,
    DUAL_REFUSE_FREQ,
    DUAL_REFUSE_THEN_SWITCH,
    DUAL_DROP_SUB_ACK,
    DUAL_REFUSE_SPLIT,
    DUAL_REFUSE_EXCHANGE,
    DUAL_BAD_EXCHANGE_ACK,
    DUAL_DROP_EXCHANGE_ACK,
    DUAL_BLANK_MEMORY,
    DUAL_UNPLUGGED,
    DUAL_ASYNC
};

struct dual_peer
{
    int fd;
    int listener;
    /* The client observes the panel and injects faults between replies. */
    atomic_int band;
    atomic_int letter[2];
    atomic_int memory[2];
    atomic_int scanning;
    atomic_int scan_starts[2];
    atomic_int voice[2];
    atomic_int ptt;
    atomic_int satmode;
    atomic_int panel_after_cmd;
    atomic_int panel_after_letter;
    atomic_int panel_after_write;
    atomic_int panel_skip;
    atomic_int panel_events_left;
    atomic_int switch_receiver;
    atomic_int switch_letter;
    atomic_int exchange_bands;
    atomic_int fault_after_event;
    atomic_int split;
    atomic_int freq[2][2];
    atomic_int mode[2][2];
    atomic_int data[2][2];
    atomic_int filter[2][2];
    atomic_int sat_rejections;
    atomic_int split_writes;
    atomic_int memory_selections;
    atomic_int fault;
    atomic_int band_queries;
    atomic_int band_selections;
    atomic_int letter_selections;
    atomic_int exchanges;
    atomic_int copies[2];
    atomic_int scan_stops[2];
    atomic_int memory_transfers;
    atomic_int freq_reads;
    atomic_int freq_writes;
    atomic_int mode_writes;
    atomic_int morse;
    atomic_int morse_stops;
    atomic_int injected;
    atomic_int requests;
    atomic_int invalid_target;
};

int dual_listen(struct dual_peer *peer);
void *run_dual_peer(void *arg);

#endif
