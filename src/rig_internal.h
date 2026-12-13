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

typedef int (*hamlib_thread_start_t)(pthread_t *thread,
                                     void *(*routine)(void *), void *arg);

HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_async_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_morse_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);

/* The thread starter rig_open() uses for its handler threads; NULL restores
 * pthread_create().  Lets a test make a late startup step fail. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_thread_start(hamlib_thread_start_t thread_start);

/* How long rig_close() waits for queued Morse to reach the radio before it
 * tells the send in progress to give up; a negative value restores the
 * default.  Lets a test reach that point without the full wait. */
HL_PRIVATE extern HAMLIB_EXPORT(void) rig_set_morse_close_drain(int ms);

/* Whether rig_stop_morse() or rig_close() has asked the send_morse() call
 * in progress to give up.  A backend that waits for the radio to take more
 * text (Kenwood KY1, the FTX-1 playing a memory) polls this and returns
 * when it is set, so the stop can get the rig lock the send holds. */
HL_PRIVATE extern HAMLIB_EXPORT(int) rig_morse_abort_requested(RIG *rig);

/* Points in the Morse send path where a test hook runs, so a test can
 * hold a thread there or see that it got there. */
enum rig_morse_test_point
{
    RIG_MORSE_AT_DEQUEUE,       /* the Morse thread is about to take text */
    RIG_MORSE_AT_SEND_LOCK,     /* a send is about to wait for the rig lock */
    RIG_MORSE_AT_CLOSE_DRAIN,   /* rig_close() starts waiting for the queue */
    RIG_MORSE_AT_STOP_LOCK,     /* rig_stop_morse() has asked sends to stop
                                   and is about to wait for the rig lock */
};

typedef void (*rig_morse_test_hook_t)(RIG *rig, enum rig_morse_test_point point);

/* Installs the hook called at each rig_morse_test_point; NULL removes it. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_morse_test_hook(rig_morse_test_hook_t hook);

typedef int (*rig_raw_prepare_t)(RIG *rig, const unsigned char *send, int send_len);
typedef void (*rig_raw_complete_t)(RIG *rig, int write_result);

/* Backend accounting around public raw I/O, under the API lock. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_raw_hooks(RIG *rig, rig_raw_prepare_t prepare,
                  rig_raw_complete_t complete);

#endif /* HAMLIB_RIG_INTERNAL_H */
