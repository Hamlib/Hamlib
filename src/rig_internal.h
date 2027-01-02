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
};

/* Settings and tones restore after every successful selection, even on
 * failure, but report only the result of the operation. */
int rig_prepare_setting(RIG *rig, vfo_t vfo, struct rig_vfo_scope *scope);
int rig_restore_vfo(RIG *rig, const struct rig_vfo_scope *scope);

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
typedef int (*rig_network_flush_prepare_t)(RIG *rig, hamlib_port_t *port);

/* Backend accounting around public raw I/O, under the API lock. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_raw_hooks(RIG *rig, rig_raw_prepare_t prepare,
                  rig_raw_complete_t complete);

/* Coordinate raw I/O outside rig_send_raw() (e.g., rigctl send_cmd w/W) with
 * any registered backend raw hooks under rig_lock(). */
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_raw_io_begin(RIG *rig, const unsigned char *send, int send_len,
                 int *locked_out);
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_raw_io_end(RIG *rig, int write_result, int locked);

/* Optional hook invoked by rig_flush_force() on network ports under
 * rig_lock(rig, 1). Return non-zero to allow network_flush(port), or 0 to
 * suppress it while a tracked pending reply is still in flight. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_network_flush_hook(RIG *rig, rig_network_flush_prepare_t prepare);

/* Run network_flush(port) coordinated with any registered flush hook under
 * rig_lock(). Returns non-zero if handled by a hook, 0 if caller should flush. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_flush_network_port(RIG *rig, hamlib_port_t *port);

/* Non-zero while rig_close() is tearing down the rig (including stream cleanup). */
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_is_closing(const RIG *rig);

/* Acquire the recursive API lock within a monotonic millisecond deadline. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_lock_until(RIG *rig, int64_t deadline_ms);

/* Declare at rig_init that each receiver has its own A and B. The backend
 * must handle Main, Sub, current and receiver-relative A/B directly. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_independent_main_sub_vfos(RIG *rig);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_has_independent_main_sub_vfos(const RIG *rig);

/* The rig's GPS service (gps.h); NULL before rig_init() has created it. */
struct gps_service;
HL_PRIVATE extern HAMLIB_EXPORT(struct gps_service *)
rig_gps_service(RIG *rig);
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_gps_service(RIG *rig, struct gps_service *svc);

#endif /* HAMLIB_RIG_INTERNAL_H */
