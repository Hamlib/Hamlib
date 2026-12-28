/*
 * Internal rig frontend interfaces.
 *
 * Never installed and not public API.  As in the other internal src/
 * headers (iofunc.h, misc.h), HAMLIB_EXPORT makes the symbols
 * reachable from out-of-library executables such as the test suite;
 * HL_PRIVATE arms a deprecation warning for any other consumer.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifndef HAMLIB_RIG_INTERNAL_H
#define HAMLIB_RIG_INTERNAL_H

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"

struct rig_vfo_scope
{
    vfo_t saved_vfo;
    vfo_t target_receiver;
    vfo_t saved_letter;
    freq_t main_before;
    bool message_accepted;
    bool check_satmode;
    bool satmode;
};

static inline void rig_restore_receiver_only(struct rig_vfo_scope *scope)
{
    scope->saved_letter = RIG_VFO_NONE;
    scope->main_before = RIG_FREQ_NONE;
}

/* RX/TX identify rows (CURR or OTHER), or NONE if unobservable. */
struct rig_passive_status
{
    vfo_t active;
    vfo_t rx, tx;
    split_t split;
    int satmode;
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    freq_t other_freq;
    rmode_t other_mode;
    pbwidth_t other_width;
};

typedef int (*rig_passive_status_t)(RIG *, struct rig_passive_status *,
                                    bool include_other);
void rig_set_passive_status_hook(RIG *rig, rig_passive_status_t observe);

typedef int (*rig_vfo_prepare_t)(RIG *, vfo_t, struct rig_vfo_scope *);
typedef int (*rig_vfo_finish_t)(RIG *, const struct rig_vfo_scope *, int);
void rig_set_vfo_hooks(RIG *rig, rig_vfo_prepare_t prepare,
                       rig_vfo_finish_t finish, setting_t global_funcs);
int rig_func_is_global(RIG *rig, setting_t func);
int rig_vfo_is_current(RIG *rig, vfo_t vfo);

int rig_prepare_setting(RIG *rig, vfo_t vfo, struct rig_vfo_scope *scope);
int rig_finish_setting(RIG *rig, const struct rig_vfo_scope *scope, int result);

static inline int rig_is_k4_family(const RIG *rig)
{
    return rig->caps->rig_model == RIG_MODEL_K4
           || rig->caps->rig_model == RIG_MODEL_K4NET;
}

static inline rig_comm_status_t rig_comm_status_load(const struct rig_state *rs)
{
    return __atomic_load_n(&rs->comm_status, __ATOMIC_RELAXED);
}

static inline void rig_comm_status_store(struct rig_state *rs,
                                         rig_comm_status_t status)
{
    __atomic_store_n(&rs->comm_status, status, __ATOMIC_RELAXED);
}

static inline int async_handler_is_running(const struct rig_state *rs)
{
    return __atomic_load_n(&rs->async_data_handler_thread_run,
                           __ATOMIC_ACQUIRE);
}

static inline void async_handler_set_running(struct rig_state *rs, int running)
{
    __atomic_store_n(&rs->async_data_handler_thread_run, running,
                     __ATOMIC_RELEASE);
}

static inline int morse_handler_is_running(const struct rig_state *rs)
{
    return __atomic_load_n(&rs->morse_data_handler_thread_run,
                           __ATOMIC_ACQUIRE);
}

static inline void morse_handler_set_running(struct rig_state *rs, int running)
{
    __atomic_store_n(&rs->morse_data_handler_thread_run, running,
                     __ATOMIC_RELEASE);
}

typedef int (*hamlib_thread_start_t)(pthread_t *thread,
                                     void *(*routine)(void *), void *arg);

HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_async_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_morse_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);

/* rig_open() with the given starter for its handler threads; rig_open()
 * passes pthread_create().  Lets a test make a late startup step fail. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_open_with_thread_start(RIG *rig, hamlib_thread_start_t thread_start);

/* How long rig_close() waits for this rig's queued Morse to reach the radio
 * before it tells the send in progress to give up; a negative value
 * restores the default.  Lets a test reach that point without the full
 * wait. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_morse_close_drain(RIG *rig, int ms);

/* Whether rig_stop_morse() or rig_close() has asked the send_morse() call
 * in progress to give up.  A backend that waits for the radio to take more
 * text (Kenwood KY1, the FTX-1 playing a memory) polls this and returns
 * when it is set, so the stop can get the rig lock the send holds. */
HL_PRIVATE extern HAMLIB_EXPORT(int) rig_morse_abort_requested(RIG *rig);

enum morse_checkpoint
{
    MORSE_STOP_PENDING,
    MORSE_BEFORE_QUEUE_PUSH,
    MORSE_BEFORE_SEND_LOCK,
    MORSE_SEND_WAITING_FOR_STOP,
};

typedef void (*morse_checkpoint_fn)(enum morse_checkpoint checkpoint,
                                    void *arg);

/* Install or clear with no Morse API calls in flight. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_morse_checkpoint(RIG *rig, morse_checkpoint_fn callback, void *arg);

typedef int (*rig_raw_prepare_t)(RIG *rig, const unsigned char *send, int send_len);
typedef void (*rig_raw_complete_t)(RIG *rig, int write_result);

/* Backend accounting around public raw I/O, under the API lock. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_raw_hooks(RIG *rig, rig_raw_prepare_t prepare,
                  rig_raw_complete_t complete);

/* Declare at rig_init that each receiver has its own A and B. The backend
 * must handle Main, Sub, current and receiver-relative A/B directly. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_independent_main_sub_vfos(RIG *rig);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_has_independent_main_sub_vfos(const RIG *rig);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_is_passive_vfo_poll(const RIG *rig);

#endif /* HAMLIB_RIG_INTERNAL_H */
