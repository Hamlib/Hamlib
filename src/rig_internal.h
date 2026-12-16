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

typedef int (*hamlib_thread_start_t)(pthread_t *thread,
                                     void *(*routine)(void *), void *arg);

HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_async_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);
HL_PRIVATE extern HAMLIB_EXPORT(int)
rig_morse_data_handler_start(RIG *rig, hamlib_thread_start_t thread_start);

typedef int (*rig_raw_prepare_t)(RIG *rig, const unsigned char *send, int send_len);
typedef void (*rig_raw_complete_t)(RIG *rig, int write_result);

/* Backend accounting around public raw I/O, under the API lock. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
rig_set_raw_hooks(RIG *rig, rig_raw_prepare_t prepare,
                  rig_raw_complete_t complete);

#endif /* HAMLIB_RIG_INTERNAL_H */
