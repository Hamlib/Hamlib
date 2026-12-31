/*
 * Hamlib Morse queue tests, run without a radio.
 *
 * rig_send_morse() only queues the text; a thread takes it from the queue
 * and hands it to the backend.  The queue exists before the thread runs, so
 * text queued right after rig_open() reaches the backend too.  A text that
 * does not fit in the queue is refused whole, and the queue keeps working.
 * Text emptied from the queue before the thread takes it is never sent, and
 * rig_stop_morse() empties the queue only while the thread is not using it.
 * Closing the rig gives queued text a bounded time to reach the radio and
 * lets a send in progress finish instead of cancelling the thread; a rig
 * opened with skip_init sends without a queue.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

/* Every test starts from the stub's defaults, also when acutest runs them
 * all in one process (--no-exec, under a debugger or a sanitizer). */
static void reset_test_state(void);
#define TEST_INIT reset_test_state()

#include "acutest.h"
#include "test_debug.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#  include <netinet/in.h>
#  include <sys/select.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "hamlib/port.h"
#include "misc.h"
#include "rig_internal.h"
#include "fifo.h"
#include "cache.h"
#include "stream.h"

/* A private model number avoids loading or modifying a production backend. */
#define TEST_MORSE_MODEL RIG_MAKE_MODEL(RIG_DUMMY, 998)

static pthread_mutex_t sent_lock = PTHREAD_MUTEX_INITIALIZER;
static char sent[256];

/* The VFOs the backend was switched to, in order. */
static vfo_t vfo_calls[8];
static int vfo_call_count;

/* The current VFO at each send_morse() call, in order. */
static vfo_t sent_on[8];

/* Like icom_set_vfo(), stub_set_vfo() then moves the current VFO in the
 * rig state, before it holds (if asked) or returns. */
static int stub_set_vfo_moves_current;
static int stub_set_vfo_skips_hold;

/* With stub_get_mode_waits_for_stop, the mode query holds until a stop has
 * been requested, like a backend waiting on the radio's answer while
 * rig_stop_morse() comes in. */
static int stub_get_mode_waits_for_stop;
static int stub_get_mode_waiting;

/* Controlled PTT and VFO state for rig_wait_morse() tests. */
static vfo_t stub_active_vfo;
static int stub_ptt_on;
static int stub_ptt_polls;
static int stub_ptt_after_close;
static int stub_stop_clears_ptt;
static int stub_closed;
static vfo_t stub_ptt_seen_vfo;
static vfo_t stub_ptt_arg_vfo;
static vfo_t stub_mode_seen_vfo;
static rmode_t stub_mode = RIG_MODE_CW;

static int stub_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    (void) vfo;

    if (__atomic_load_n(&stub_get_mode_waits_for_stop, __ATOMIC_ACQUIRE))
    {
        int i;

        __atomic_store_n(&stub_get_mode_waiting, 1, __ATOMIC_RELEASE);

        /* 10 s is far beyond what a stop should take to be requested. */
        for (i = 0; i < 1000 && !rig_morse_abort_requested(rig); i++)
        {
            hl_usleep(10 * 1000);
        }
    }

    __atomic_store_n(&stub_mode_seen_vfo,
                     __atomic_load_n(&stub_active_vfo, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    *mode = stub_mode;
    *width = 500;
    return RIG_OK;
}

/* The stub can hold the next stub_holds sends at a checkpoint inside
 * send_morse(), like a backend that is talking to a slow radio.  With
 * stub_holds_until_released it stays there until the test sets
 * stub_release, whatever the core asks.  With stub_waits_for_abort it then
 * goes on only once the core abandons the send, as a backend does while
 * the radio reports its keyer buffer full (Kenwood KY1) or a memory still
 * playing (FTX-1). */
static int stub_holds;
static int stub_waits_for_abort;
static int stub_holds_until_released;
static int stub_release;
static int stub_waiting;
static int stub_leaves;     /* times a call has left the checkpoint */

/* Like the FTX-1, which checks for a stop before it plays anything: a
 * send that arrives with a stop outstanding returns without sending. */
static int stub_drops_when_aborted;

/* What the next send_morse() call returns instead of sending, once it has
 * left the checkpoint: a backend whose write failed (newcat returns
 * -RIG_EINVAL when its KM write fails). */
static int stub_next_send_rc;

/* How the text arrived: number of send_morse() calls and the longest and
 * shortest one. */
static int send_calls;
static int stub_entered;    /* send_morse() calls, abandoned ones too; atomic */
static int longest_send;
static int shortest_send;

static int released(void)
{
    return __atomic_load_n(&stub_release, __ATOMIC_ACQUIRE);
}

/* Returns whether the send was abandoned. */
static int hold_at_checkpoint(RIG *rig)
{
    int abandoned = 0;
    int i;

    __atomic_store_n(&stub_waiting, 1, __ATOMIC_RELEASE);

    /* 10 s is far beyond what a stop or close should take. */
    for (i = 0; i < 1000; i++)
    {
        if (stub_holds_until_released && !released())
        {
            hl_usleep(10 * 1000);
            continue;
        }

        if (!stub_waits_for_abort)
        {
            break;
        }

        if (rig_morse_abort_requested(rig))
        {
            abandoned = 1;
            break;
        }

        hl_usleep(10 * 1000);
    }

    /* A release lets one hold go. */
    __atomic_store_n(&stub_release, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_waiting, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&stub_leaves, 1, __ATOMIC_RELEASE);
    return abandoned;
}

static int stub_is_waiting(void)
{
    int i;

    for (i = 0; i < 300 && !__atomic_load_n(&stub_waiting, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    return __atomic_load_n(&stub_waiting, __ATOMIC_ACQUIRE);
}

/* Lets the held call go and waits until it has left the checkpoint.  It
 * counts the calls that left: a call can leave and the next one arrive
 * between two looks, so stub_waiting may never be seen clear. */
static void release_stub(void)
{
    int left = __atomic_load_n(&stub_leaves, __ATOMIC_ACQUIRE);
    int i;

    __atomic_store_n(&stub_release, 1, __ATOMIC_RELEASE);

    for (i = 0; i < 300 && __atomic_load_n(&stub_leaves, __ATOMIC_ACQUIRE) == left;
            i++)
    {
        hl_usleep(10 * 1000);
    }
}

/* Holds the next stub_holds calls at the checkpoint, whichever backend
 * entry they come through. */
static int hold_if_asked(RIG *rig)
{
    if (__atomic_load_n(&stub_holds, __ATOMIC_ACQUIRE) <= 0)
    {
        return 0;
    }

    __atomic_sub_fetch(&stub_holds, 1, __ATOMIC_ACQ_REL);
    return hold_at_checkpoint(rig);
}

/* Runs on the Morse thread: records what the backend was asked to send. */
static int stub_send_morse(RIG *rig, vfo_t vfo, const char *msg)
{
    (void) vfo;
    __atomic_add_fetch(&stub_entered, 1, __ATOMIC_ACQ_REL);

    if (stub_drops_when_aborted && rig_morse_abort_requested(rig))
    {
        return RIG_OK;
    }

    if (hold_if_asked(rig))
    {
        return RIG_OK;  /* abandoned, as the backends do */
    }

    int rc = __atomic_exchange_n(&stub_next_send_rc, RIG_OK, __ATOMIC_ACQ_REL);

    if (rc != RIG_OK)
    {
        return rc;
    }

    pthread_mutex_lock(&sent_lock);
    strncat(sent, msg, sizeof(sent) - strlen(sent) - 1);

    if (send_calls < (int)(sizeof(sent_on) / sizeof(sent_on[0])))
    {
        sent_on[send_calls] = rig_get_current_vfo_state(rig);
    }

    send_calls++;

    if ((int) strlen(msg) > longest_send)
    {
        longest_send = (int) strlen(msg);
    }

    if (send_calls == 1 || (int) strlen(msg) < shortest_send)
    {
        shortest_send = (int) strlen(msg);
    }

    pthread_mutex_unlock(&sent_lock);
    return RIG_OK;
}

static int stop_calls;

static int stub_stop_morse(RIG *rig, vfo_t vfo)
{
    (void) rig;
    (void) vfo;

    if (__atomic_load_n(&stub_stop_clears_ptt, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&stub_ptt_on, 0, __ATOMIC_RELEASE);
    }

    __atomic_add_fetch(&stop_calls, 1, __ATOMIC_RELEASE);
    return RIG_OK;
}

/* What stub_set_vfo() returns; a radio may refuse a VFO switch. */
static int stub_set_vfo_rc;

static int stub_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    (void) rig;

    if (__atomic_load_n(&stub_closed, __ATOMIC_ACQUIRE))
    {
        __atomic_add_fetch(&stub_ptt_after_close, 1, __ATOMIC_RELEASE);
    }

    __atomic_store_n(&stub_ptt_arg_vfo, vfo, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_seen_vfo,
                     __atomic_load_n(&stub_active_vfo, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    *ptt = __atomic_load_n(&stub_ptt_on, __ATOMIC_ACQUIRE)
           ? RIG_PTT_ON : RIG_PTT_OFF;
    __atomic_add_fetch(&stub_ptt_polls, 1, __ATOMIC_RELEASE);
    return RIG_OK;
}

static int stub_set_vfo(RIG *rig, vfo_t vfo)
{
    if (stub_set_vfo_rc == RIG_OK)
    {
        __atomic_store_n(&stub_active_vfo, vfo, __ATOMIC_RELEASE);
    }

    if (stub_set_vfo_moves_current && stub_set_vfo_rc == RIG_OK)
    {
        rig_set_current_vfo_state(rig, vfo);
    }

    if (!stub_set_vfo_skips_hold)
    {
        hold_if_asked(rig);
    }

    pthread_mutex_lock(&sent_lock);

    if (vfo_call_count < (int)(sizeof(vfo_calls) / sizeof(vfo_calls[0])))
    {
        vfo_calls[vfo_call_count] = vfo;
    }

    vfo_call_count++;
    pthread_mutex_unlock(&sent_lock);
    return stub_set_vfo_rc;
}

static int close_saw_send_leave;

static int stub_rig_close(RIG *rig)
{
    (void) rig;
    __atomic_store_n(&stub_closed, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&close_saw_send_leave,
                     __atomic_load_n(&stub_leaves, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    return RIG_OK;
}

static struct rig_caps morse_caps =
{
    .rig_model = TEST_MORSE_MODEL,
    .model_name = "Morse queue test",
    .mfg_name = "Hamlib",
    .version = "1",
    .copyright = "LGPL",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 200,
    .retry = 0,
    .rig_close = stub_rig_close,
    .get_mode = stub_get_mode,
    .set_vfo = stub_set_vfo,
    .send_morse = stub_send_morse,
    .stop_morse = stub_stop_morse,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS,
};

static void forget_sent(void)
{
    pthread_mutex_lock(&sent_lock);
    sent[0] = '\0';
    send_calls = 0;
    longest_send = 0;
    shortest_send = 0;
    vfo_call_count = 0;
    pthread_mutex_unlock(&sent_lock);
    __atomic_store_n(&stop_calls, 0, __ATOMIC_RELEASE);
}

static void reset_test_state(void)
{
    forget_sent();
    stub_mode = RIG_MODE_CW;
    __atomic_store_n(&close_saw_send_leave, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_holds, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_release, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_waiting, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_leaves, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_entered, 0, __ATOMIC_RELEASE);
    stub_waits_for_abort = 0;
    stub_holds_until_released = 0;
    stub_drops_when_aborted = 0;
    __atomic_store_n(&stub_next_send_rc, RIG_OK, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_get_mode_waits_for_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_get_mode_waiting, 0, __ATOMIC_RELEASE);
    stub_set_vfo_rc = RIG_OK;
    stub_set_vfo_moves_current = 0;
    stub_set_vfo_skips_hold = 0;
    __atomic_store_n(&stub_active_vfo, RIG_VFO_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_on, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_polls, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_after_close, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_stop_clears_ptt, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_closed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_seen_vfo, RIG_VFO_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_ptt_arg_vfo, RIG_VFO_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_mode_seen_vfo, RIG_VFO_NONE, __ATOMIC_RELEASE);
    morse_caps.morse_qsize = 0;
    morse_caps.ptt_type = RIG_PTT_NONE;
    morse_caps.targetable_vfo = 0;
    morse_caps.get_ptt = NULL;
    morse_caps.set_vfo = stub_set_vfo;
    morse_caps.stop_morse = stub_stop_morse;
    skip_init = 0;
}

static RIG *open_test_rig(void)
{
    static int registered;
    RIG *rig;

    if (!registered)
    {
        if (rig_register(&morse_caps) != RIG_OK)
        {
            return NULL;
        }

        registered = 1;
    }

    forget_sent();
    rig = rig_init(TEST_MORSE_MODEL);

    if (rig == NULL)
    {
        return NULL;
    }

    /* Polling would add an unrelated background thread to this fixture. */
    STATE(rig)->poll_interval = 0;

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        return NULL;
    }

    return rig;
}

static int sent_equals(const char *text)
{
    int equal;

    pthread_mutex_lock(&sent_lock);
    equal = strcmp(sent, text) == 0;
    pthread_mutex_unlock(&sent_lock);
    return equal;
}

/* The thread takes the queue every 100 ms; 3 s is far beyond that. */
static void wait_until_sent(const char *text)
{
    int i;

    for (i = 0; i < 300 && !sent_equals(text); i++)
    {
        hl_usleep(10 * 1000);
    }
}

static void *(*late_routine)(void *);

static void *late_trampoline(void *arg)
{
    hl_usleep(100 * 1000);
    return late_routine(arg);
}

/* Runs the Morse thread 100 ms late, as a busy system may schedule a new
 * thread only after rig_open() has returned. */
static int late_thread_start(pthread_t *thread, void *(*routine)(void *),
                             void *arg)
{
    late_routine = routine;
    return pthread_create(thread, NULL, late_trampoline, arg);
}

static void test_text_queued_before_the_thread_runs_is_sent(void)
{
    RIG *rig;

    /* skip_init: rig_open() starts no thread; the test starts it late. */
    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_morse_data_handler_start(rig, late_thread_start) == RIG_OK);
    /* rig_send_morse() would dereference a missing queue. */
    TEST_ASSERT_(STATE(rig)->fifo_morse != NULL,
                 "the Morse queue exists before its thread runs");
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_CHECK(sent_equals("E"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_uncertain_morse_delivery(void)
{
    RIG *rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    rig_set_independent_main_sub_vfos(rig);
    __atomic_store_n(&stub_next_send_rc, -RIG_ETIMEOUT, __ATOMIC_RELEASE);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "CQ") == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 1);
    rig_cleanup(rig);
}

static void test_receiver_mode_is_checked_at_dispatch(void)
{
    RIG *rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    rig_set_independent_main_sub_vfos(rig);

    /* Hold the dispatch lock until the panel has left CW. */
    rig_lock(rig, 1);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    stub_mode = RIG_MODE_USB;
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "T") == -RIG_EINVAL);
    rig_lock(rig, 0);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(sent_equals(""));
    rig_cleanup(rig);
}

static void test_text_longer_than_the_queue_is_refused(void)
{
    static char too_long[HAMLIB_FIFO_SIZE + 1];
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    memset(too_long, 'E', HAMLIB_FIFO_SIZE);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, too_long) == -RIG_EDOM);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(sent_equals(""));
    TEST_MSG("sent: \"%.20s\"", sent);
    rig_cleanup(rig);
}

struct after_refused_text
{
    RIG *rig;
    int send_rc;
    int close_rc;
    int done;
};

static void *send_and_close(void *arg)
{
    struct after_refused_text *run = arg;

    run->send_rc = rig_send_morse(run->rig, RIG_VFO_CURR, "T");
    wait_until_sent("ET");
    run->close_rc = rig_close(run->rig);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_queue_works_after_a_refused_text(void)
{
    static char too_long[HAMLIB_FIFO_SIZE + 1];
    struct after_refused_text run = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();
    int i;

    TEST_ASSERT(rig != NULL);
    /* A sent text moves the queue's read position off its first slot. */
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_ASSERT(sent_equals("E"));
    memset(too_long, 'E', HAMLIB_FIFO_SIZE);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, too_long) == -RIG_EDOM);

    /* A queue left locked blocks both calls for good, hence the deadline. */
    run.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, send_and_close, &run) == 0);

    for (i = 0; i < 1000 && !__atomic_load_n(&run.done, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    TEST_ASSERT_(__atomic_load_n(&run.done, __ATOMIC_ACQUIRE),
                 "sending and closing finish within 10 s");
    pthread_join(thread, NULL);
    TEST_CHECK(run.send_rc == RIG_OK);
    TEST_CHECK(sent_equals("ET"));
    TEST_MSG("sent: \"%.20s\"", sent);
    TEST_CHECK(run.close_rc == RIG_OK);
    rig_cleanup(rig);
}

static void test_text_emptied_before_it_is_taken_is_not_sent(void)
{
    RIG *rig = open_test_rig();
    FIFO_RIG *fifo;

    TEST_ASSERT(rig != NULL);
    fifo = STATE(rig)->fifo_morse;

    /* Holding the queue's mutex stops the thread at its next look at the
     * queue (every 100 ms), after it may already have seen the text. */
    pthread_mutex_lock(&fifo->mutex);
    fifo->data[fifo->tail] = 'E';
    fifo->tail = (fifo->tail + 1) % HAMLIB_FIFO_SIZE;
    hl_usleep(300 * 1000);
    /* Empty the queue as resetFIFO() does for rig_stop_morse(). */
    fifo->head = fifo->tail;
    pthread_mutex_unlock(&fifo->mutex);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(sent_equals(""));
    TEST_MSG("sent %d bytes, first 0x%02x", (int) strlen(sent),
             (unsigned char) sent[0]);
    rig_cleanup(rig);
}

static void *stop_morse(void *arg)
{
    return (void *)(intptr_t) rig_stop_morse(arg, RIG_VFO_CURR);
}

static void test_stop_waits_until_the_queue_is_free(void)
{
    RIG *rig = open_test_rig();
    FIFO_RIG *fifo;
    pthread_t thread;
    void *stop_rc;
    int emptied_while_held;

    TEST_ASSERT(rig != NULL);
    fifo = STATE(rig)->fifo_morse;

    /* The test holds the queue's mutex as the thread does while it takes a
     * character; a stop must not empty the queue meanwhile. */
    pthread_mutex_lock(&fifo->mutex);
    fifo->data[fifo->tail] = 'E';
    fifo->tail = (fifo->tail + 1) % HAMLIB_FIFO_SIZE;
    TEST_ASSERT(pthread_create(&thread, NULL, stop_morse, rig) == 0);
    hl_usleep(300 * 1000);
    emptied_while_held = fifo->head == fifo->tail;
    pthread_mutex_unlock(&fifo->mutex);
    pthread_join(thread, &stop_rc);

    TEST_CHECK_(!emptied_while_held,
                "rig_stop_morse() leaves the queue alone while it is in use");
    TEST_CHECK((intptr_t) stop_rc == RIG_OK);
    pthread_mutex_lock(&fifo->mutex);
    TEST_CHECK_(fifo->head == fifo->tail,
                "the queue is empty once rig_stop_morse() returns");
    pthread_mutex_unlock(&fifo->mutex);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

struct direct_send
{
    RIG *rig;
    vfo_t vfo;      /* RIG_VFO_NONE sends to the current VFO */
    const char *text;
    int send_rc;
    int done;
};

static void *send_direct(void *arg)
{
    struct direct_send *run = arg;
    vfo_t vfo = run->vfo == RIG_VFO_NONE ? RIG_VFO_CURR : run->vfo;

    run->send_rc = rig_send_morse(run->rig, vfo, run->text);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

struct stop_run
{
    RIG *rig;
    int stop_rc;
    int done;
};

static void *stop_direct(void *arg)
{
    struct stop_run *run = arg;

    run->stop_rc = rig_stop_morse(run->rig, RIG_VFO_CURR);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Waits up to 5 s for a run's done flag; a stuck call fails the test. */
static int finished(const int *done)
{
    int64_t deadline = rig_monotonic_ms() + 5000;

    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)
            && rig_monotonic_ms() < deadline)
    {
        hl_usleep(10 * 1000);
    }

    return __atomic_load_n(done, __ATOMIC_ACQUIRE);
}

struct close_run
{
    RIG *rig;
    int close_rc;
    int done;
};

static void *close_rig(void *arg)
{
    struct close_run *run = arg;

    run->close_rc = rig_close(run->rig);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Waits up to 3 s for rig_stop_morse() or rig_close() to ask the send in
 * progress to stop.  rig_close() does so only once it has given up on
 * draining the queue and is about to join the Morse thread: the point
 * where the old code cancelled the thread instead. */
static int stop_requested(RIG *rig)
{
    int i;

    for (i = 0; i < 300 && !rig_morse_abort_requested(rig); i++)
    {
        hl_usleep(10 * 1000);
    }

    return rig_morse_abort_requested(rig);
}

static void test_close_while_sending_releases_the_rig_lock(void)
{
    struct close_run run = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();
    int lock_rc;

    TEST_ASSERT(rig != NULL);
    rig_set_morse_close_drain(rig, 200);
    stub_holds = 1;
    stub_holds_until_released = 1;
    __atomic_store_n(&stub_release, 0, __ATOMIC_RELEASE);
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    TEST_ASSERT_(stub_is_waiting(), "the Morse thread is inside send_morse()");

    /* The thread holds the rig lock while it sends.  The stub is held
     * until the close has reached its shutdown of the Morse thread, so a
     * cancel there would cut the send short and leave the lock held. */
    run.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, close_rig, &run) == 0);
    TEST_ASSERT_(stop_requested(rig),
                 "rig_close() has reached the Morse thread shutdown");
    TEST_CHECK_(!__atomic_load_n(&run.done, __ATOMIC_ACQUIRE),
                "rig_close() waits for the send in progress");
    __atomic_store_n(&stub_release, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(finished(&run.done),
                 "rig_close() finishes within 5 s of the send");
    pthread_join(thread, NULL);
    stub_holds_until_released = 0;
    TEST_CHECK(run.close_rc == RIG_OK);
    TEST_CHECK_(sent_equals("E"), "the send in progress finished");
    TEST_MSG("sent: \"%s\"", sent);

    lock_rc = pthread_mutex_trylock(&STATE(rig)->api_mutex);
    TEST_CHECK_(lock_rc == 0, "the rig lock is free after rig_close()");

    if (lock_rc == 0)
    {
        pthread_mutex_unlock(&STATE(rig)->api_mutex);
    }

    rig_cleanup(rig);
}

/* Waits up to 3 s for rig_close() to have stopped the Morse thread's run
 * flag, which it does just before it waits for the queue to drain, then
 * gives it 100 ms to get into that wait. */
static int close_is_draining(RIG *rig)
{
    int i;

    for (i = 0; i < 300 && morse_handler_is_running(STATE(rig)); i++)
    {
        hl_usleep(10 * 1000);
    }

    hl_usleep(100 * 1000);
    return !morse_handler_is_running(STATE(rig));
}

/* An application may queue text and close the rig at once, before the
 * Morse thread has taken the text.  The close must let the text reach the
 * radio first, through a backend that drops a send once a stop is
 * outstanding, rather than stop the thread on the spot.  The test holds
 * the queue's mutex until the close is draining the queue, so the thread
 * cannot take the text before the close began. */
static void test_close_sends_text_queued_just_before_it(void)
{
    struct close_run run = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();
    FIFO_RIG *fifo;

    TEST_ASSERT(rig != NULL);
    fifo = STATE(rig)->fifo_morse;
    stub_drops_when_aborted = 1;
    pthread_mutex_lock(&fifo->mutex);
    fifo->data[fifo->tail] = 'E';
    fifo->tail = (fifo->tail + 1) % HAMLIB_FIFO_SIZE;

    run.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, close_rig, &run) == 0);
    TEST_CHECK_(close_is_draining(rig), "rig_close() is draining the queue");
    TEST_CHECK_(!rig_morse_abort_requested(rig),
                "rig_close() has not asked for a stop while it drains");
    TEST_CHECK_(sent_equals(""), "nothing went out before the close began");
    pthread_mutex_unlock(&fifo->mutex);

    TEST_ASSERT_(finished(&run.done), "rig_close() finishes within 5 s");
    pthread_join(thread, NULL);
    stub_drops_when_aborted = 0;
    TEST_CHECK(run.close_rc == RIG_OK);
    TEST_CHECK_(sent_equals("E"), "the queued text was sent before the close");
    TEST_MSG("sent: \"%s\"", sent);
    rig_cleanup(rig);
}

static void test_close_returns_when_the_radio_takes_no_more_text(void)
{
    struct close_run run = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();
    int lock_rc;

    TEST_ASSERT(rig != NULL);
    rig_set_morse_close_drain(rig, 200);
    stub_holds = 1;
    stub_waits_for_abort = 1;
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    TEST_ASSERT_(stub_is_waiting(), "the backend is waiting on the radio");

    /* The thread holds the rig lock while the backend waits; a close must
     * make that wait give up rather than block behind it. */
    run.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, close_rig, &run) == 0);

    TEST_ASSERT_(finished(&run.done), "rig_close() finishes within 5 s");
    stub_waits_for_abort = 0;
    pthread_join(thread, NULL);
    TEST_CHECK(run.close_rc == RIG_OK);
    TEST_CHECK(sent_equals(""));

    lock_rc = pthread_mutex_trylock(&STATE(rig)->api_mutex);
    TEST_CHECK_(lock_rc == 0, "the rig lock is free after rig_close()");

    if (lock_rc == 0)
    {
        pthread_mutex_unlock(&STATE(rig)->api_mutex);
    }

    rig_cleanup(rig);
}

/* Queues "E" while the test holds the rig lock (the lock is recursive, so
 * rig_send_morse() still runs) and waits until the Morse thread has taken
 * it from the queue.  The thread then has the text in hand and waits for
 * the rig lock, which the caller still holds. */
static int thread_waits_for_the_lock_with_text(RIG *rig)
{
    FIFO_RIG *fifo = STATE(rig)->fifo_morse;
    int i;

    pthread_mutex_lock(&STATE(rig)->api_mutex);

    if (rig_send_morse(rig, RIG_VFO_CURR, "E") != RIG_OK)
    {
        return 0;
    }

    for (i = 0; i < 300 && hl_peek(fifo) >= 0; i++)
    {
        hl_usleep(10 * 1000);
    }

    return hl_peek(fifo) < 0;
}

/* The Morse thread has taken text from the queue and waits for the rig
 * lock when rig_close() gives up on the queue and asks the send to stop.
 * The thread must see that request once it gets the lock: a send that
 * went out regardless would wait for the radio for good, holding the
 * close in its join. */
static void test_text_taken_before_close_gives_up_is_not_sent(void)
{
    struct close_run run = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    rig_set_morse_close_drain(rig, 200);
    stub_holds = 1;
    stub_waits_for_abort = 1;
    TEST_ASSERT_(thread_waits_for_the_lock_with_text(rig),
                 "the Morse thread waits for the rig lock with the text");

    run.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, close_rig, &run) == 0);
    TEST_CHECK_(stop_requested(rig), "rig_close() gave up on the queue");
    pthread_mutex_unlock(&STATE(rig)->api_mutex);

    TEST_ASSERT_(finished(&run.done), "rig_close() finishes within 5 s");
    pthread_join(thread, NULL);
    stub_waits_for_abort = 0;
    TEST_CHECK(run.close_rc == RIG_OK);
    TEST_CHECK_(sent_equals(""), "the text taken before the stop was dropped");
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK_(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 0,
                "the backend was asked to send the dropped text");
    rig_cleanup(rig);
}

/* Likewise for rig_stop_morse(): text the Morse thread took before the
 * stop must not go out once the thread gets the rig lock, whether that is
 * before or after the stop's own turn with it. */
static void test_text_taken_before_a_stop_is_not_sent(void)
{
    struct stop_run stop = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT_(thread_waits_for_the_lock_with_text(rig),
                 "the Morse thread waits for the rig lock with the text");

    stop.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, stop_direct, &stop) == 0);
    TEST_CHECK_(stop_requested(rig), "rig_stop_morse() asked the send to stop");
    pthread_mutex_unlock(&STATE(rig)->api_mutex);

    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    pthread_join(thread, NULL);
    TEST_CHECK(stop.stop_rc == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK_(sent_equals(""), "the text taken before the stop was dropped");
    TEST_MSG("sent: \"%s\"", sent);
    rig_cleanup(rig);
}

/* A backend takes at most morse_qsize characters per call and reports
 * success for them (the IC-7300 takes 30), so the rest would be lost. */
static void test_direct_send_honors_the_backend_chunk_size(void)
{
    RIG *rig;

    morse_caps.morse_qsize = 3;
    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse == NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "ABCDEFG") == RIG_OK);
    TEST_CHECK(sent_equals("ABCDEFG"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK_(send_calls == 3, "sent in %d calls", send_calls);
    TEST_CHECK_(longest_send == 3, "longest call sent %d characters",
                longest_send);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    morse_caps.morse_qsize = 0;
    rig_cleanup(rig);
}

/* A lone character plays a keyer memory on Yaesu rigs, so the tail of a
 * longer text must never go out as a call of its own: with 3 characters
 * a call, "ABCD" goes as "AB" and "CD", directly and through the queue. */
static void test_text_never_ends_in_a_lone_character(void)
{
    RIG *rig;

    morse_caps.morse_qsize = 3;
    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "ABCD") == RIG_OK);
    TEST_CHECK(sent_equals("ABCD"));
    TEST_CHECK_(send_calls == 2 && shortest_send == 2,
                "direct: %d calls, shortest %d", send_calls, shortest_send);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);

    rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse != NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "ABCD") == RIG_OK);
    wait_until_sent("ABCD");
    TEST_CHECK(sent_equals("ABCD"));
    TEST_CHECK_(send_calls == 2 && shortest_send == 2,
                "queued: %d calls, shortest %d", send_calls, shortest_send);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);

    /* A rig that takes one character a call still gets every one. */
    morse_caps.morse_qsize = 1;
    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "AB") == RIG_OK);
    TEST_CHECK(sent_equals("AB"));
    TEST_CHECK_(send_calls == 2, "one a call: %d calls", send_calls);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    morse_caps.morse_qsize = 0;
    rig_cleanup(rig);
}

/* The direct path drops what the queue drops: CR, LF and characters with
 * the high bit set.  On the FTX-1 a lone digit plays a keyer memory, so
 * "2\n" must reach the backend as "2", as it does through the queue. */
static void test_direct_send_drops_what_the_queue_drops(void)
{
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "2\n") == RIG_OK);
    TEST_CHECK(sent_equals("2"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK_(send_calls == 1 && longest_send == 1,
                "one call of %d characters (%d calls)", longest_send, send_calls);
    forget_sent();
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "\xc3\xa9" "E\r\nT") == RIG_OK);
    TEST_CHECK(sent_equals("ET"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* A send to another VFO goes to the backend directly, with or without a
 * queue.  It must be chunked like a send to the current VFO, and the rig
 * lock must be held from the switch to that VFO until the switch back. */
static void test_direct_send_to_another_vfo_is_chunked_under_the_lock(void)
{
    struct direct_send run = { 0 };
    pthread_t thread;
    RIG *rig;
    int step;

    morse_caps.morse_qsize = 3;
    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    /* Five backend calls: switch, three chunks, switch back.  Each is held
     * so the test can see whether the lock is held at that point. */
    stub_holds = 5;
    stub_holds_until_released = 1;
    __atomic_store_n(&stub_release, 0, __ATOMIC_RELEASE);
    run.rig = rig;
    run.vfo = RIG_VFO_B;
    run.text = "ABCDEFG";
    TEST_ASSERT(pthread_create(&thread, NULL, send_direct, &run) == 0);

    for (step = 0; step < 5; step++)
    {
        int lock_rc;

        TEST_ASSERT_(stub_is_waiting(), "the backend is in call %d", step + 1);
        lock_rc = pthread_mutex_trylock(&STATE(rig)->api_mutex);
        TEST_CHECK_(lock_rc == EBUSY, "the rig lock is held during call %d",
                    step + 1);

        if (lock_rc == 0)
        {
            pthread_mutex_unlock(&STATE(rig)->api_mutex);
        }

        release_stub();
    }

    stub_holds_until_released = 0;
    TEST_ASSERT_(finished(&run.done), "the send returns within 5 s");
    pthread_join(thread, NULL);
    TEST_CHECK(run.send_rc == RIG_OK);
    TEST_CHECK(sent_equals("ABCDEFG"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK_(send_calls == 3, "sent in %d calls", send_calls);
    TEST_CHECK_(longest_send == 3, "longest call sent %d characters",
                longest_send);
    TEST_CHECK_(vfo_call_count == 2 && vfo_calls[0] == RIG_VFO_B
                && vfo_calls[1] == RIG_VFO_A,
                "switched to VFO B and back to A (%d switches)", vfo_call_count);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    morse_caps.morse_qsize = 0;
    rig_cleanup(rig);
}

/* A switch the radio refused leaves the rig where it was: nothing is
 * sent, and there is nothing to switch back from. */
static void test_direct_send_to_a_vfo_the_rig_refuses(void)
{
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    stub_set_vfo_rc = -RIG_EIO;
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_B, "E") == -RIG_EIO);
    stub_set_vfo_rc = RIG_OK;
    TEST_CHECK(sent_equals(""));
    TEST_CHECK_(vfo_call_count == 1 && vfo_calls[0] == RIG_VFO_B,
                "one switch, to VFO B (%d switches)", vfo_call_count);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* Puts CW mode in the cache, so rig_send_morse() gets the mode without
 * waiting for the rig lock and only the send itself waits for it. */
static void cache_cw_mode(RIG *rig)
{
    rmode_t mode;
    pbwidth_t width;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60 * 1000);
    rig_get_mode(rig, RIG_VFO_CURR, &mode, &width);
}

struct morse_checkpoints
{
    int stop_pending;
    int hold_stop;
    int release_stop;
    int before_queue_push;
    int hold_queue_push;
    int release_queue_push;
    int send_waiting;
    int before_send_lock;
    int release_send;
    int hold_send;
    int timed_out;
};

static void record_morse_checkpoint(enum morse_checkpoint checkpoint, void *arg)
{
    struct morse_checkpoints *state = arg;

    switch (checkpoint)
    {
    case MORSE_STOP_PENDING:
        __atomic_store_n(&state->stop_pending, 1, __ATOMIC_RELEASE);

        if (state->hold_stop)
        {
            if (!finished(&state->release_stop))
            {
                __atomic_store_n(&state->timed_out, 1, __ATOMIC_RELEASE);
            }
        }

        break;

    case MORSE_BEFORE_QUEUE_PUSH:
        if (state->hold_queue_push)
        {
            __atomic_store_n(&state->before_queue_push, 1, __ATOMIC_RELEASE);

            if (!finished(&state->release_queue_push))
            {
                __atomic_store_n(&state->timed_out, 1, __ATOMIC_RELEASE);
            }
        }

        break;

    case MORSE_BEFORE_SEND_LOCK:
        if (state->hold_send)
        {
            __atomic_store_n(&state->before_send_lock, 1, __ATOMIC_RELEASE);

            if (!finished(&state->release_send))
            {
                __atomic_store_n(&state->timed_out, 1, __ATOMIC_RELEASE);
            }
        }

        break;

    case MORSE_SEND_WAITING_FOR_STOP:
        __atomic_store_n(&state->send_waiting, 1, __ATOMIC_RELEASE);
        break;
    }
}

/* A send to a named VFO must decide whether to queue while holding the
 * rig lock. A was current during the mode query, but after the rig moves
 * to B the backend cannot switch back to A. */
static void test_direct_send_after_the_vfo_changed_on_a_rig_without_set_vfo(
    void)
{
    struct morse_checkpoints checkpoint = { .hold_send = 1 };
    struct direct_send run = { .vfo = RIG_VFO_A, .text = "E" };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    morse_caps.set_vfo = NULL;
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);
    run.rig = rig;

    TEST_ASSERT(pthread_create(&thread, NULL, send_direct, &run) == 0);
    TEST_CHECK_(finished(&checkpoint.before_send_lock),
                "the send passed its mode query");
    rig_set_current_vfo_state(rig, RIG_VFO_B);
    __atomic_store_n(&checkpoint.release_send, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(finished(&run.done), "the send returns within 5 s");
    pthread_join(thread, NULL);
    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(!checkpoint.timed_out);
    TEST_CHECK_(run.send_rc == -RIG_ENAVAIL, "the send returned %d", run.send_rc);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(stub_entered == 0);
    morse_caps.set_vfo = stub_set_vfo;
    rig_cleanup(rig);
}

static void test_queued_send_racing_close_is_rejected_and_reopen_is_clean(void)
{
    struct morse_checkpoints checkpoint = { .hold_queue_push = 1 };
    struct direct_send send = { .vfo = RIG_VFO_CURR, .text = "LATE" };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse != NULL);
    send.rig = rig;
    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);

    TEST_ASSERT(pthread_create(&thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(finished(&checkpoint.before_queue_push),
                 "the queued send passed its mode query");

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(STATE(rig)->fifo_morse == NULL);
    __atomic_store_n(&checkpoint.release_queue_push, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(finished(&send.done), "the late queued send returns");
    pthread_join(thread, NULL);

    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(!__atomic_load_n(&checkpoint.timed_out, __ATOMIC_ACQUIRE));
    TEST_CHECK_(send.send_rc == -RIG_EINVAL,
                "late queued send returned %d", send.send_rc);
    TEST_CHECK(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 0);
    TEST_CHECK(sent_equals(""));

    /* Reopen must start with a clean queue and no stale text from the race. */
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "OK") == RIG_OK);
    wait_until_sent("OK");
    TEST_CHECK_(sent_equals("OK"), "reopen sent only fresh text");
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_queued_send_during_close_drain_is_rejected(void)
{
    struct close_run close_op = { 0 };
    pthread_t close_thread;
    FIFO_RIG *fifo;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    cache_cw_mode(rig);
    fifo = STATE(rig)->fifo_morse;
    TEST_ASSERT(fifo != NULL);

    pthread_mutex_lock(&fifo->mutex);
    fifo->data[fifo->tail] = 'A';
    fifo->tail = (fifo->tail + 1) % HAMLIB_FIFO_SIZE;

    close_op.rig = rig;
    TEST_ASSERT(pthread_create(&close_thread, NULL, close_rig, &close_op) == 0);
    TEST_ASSERT_(close_is_draining(rig), "rig_close() is draining the queue");

    /* Close has shut queue admission while draining pre-close text; a new
     * send must be rejected rather than fall back to direct backend I/O. */
    TEST_CHECK_(rig_send_morse(rig, RIG_VFO_CURR, "LATE") == -RIG_EINVAL,
                "send during close drain is rejected");
    TEST_CHECK_(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 0,
                "rejected send did not bypass to backend");

    pthread_mutex_unlock(&fifo->mutex);
    TEST_ASSERT_(finished(&close_op.done), "rig_close() finishes draining");
    pthread_join(close_thread, NULL);
    TEST_CHECK(close_op.close_rc == RIG_OK);
    TEST_CHECK_(sent_equals("A"), "only pre-close queued text was drained");
    TEST_MSG("sent: \"%s\"", sent);
    rig_cleanup(rig);
}

static void test_named_same_vfo_send_racing_close_is_rejected(void)
{
    struct morse_checkpoints checkpoint = { .hold_send = 1 };
    struct direct_send send = { .vfo = RIG_VFO_A, .text = "LATE" };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    send.rig = rig;
    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);

    TEST_ASSERT(pthread_create(&thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(finished(&checkpoint.before_send_lock),
                 "the named-VFO send passed its mode query");

    TEST_CHECK(rig_close(rig) == RIG_OK);
    __atomic_store_n(&checkpoint.release_send, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(finished(&send.done), "the late named-VFO send returns");
    pthread_join(thread, NULL);

    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(!__atomic_load_n(&checkpoint.timed_out, __ATOMIC_ACQUIRE));
    TEST_CHECK_(send.send_rc == -RIG_EINVAL,
                "late named-VFO send returned %d", send.send_rc);
    TEST_CHECK(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 0);
    rig_cleanup(rig);
}

static void test_stop_morse_racing_close_skips_freed_fifo_and_closed_backend(
    void)
{
    struct morse_checkpoints checkpoint = { .hold_stop = 1 };
    struct stop_run stop = { 0 };
    pthread_t thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse != NULL);
    stop.rig = rig;
    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);

    TEST_ASSERT(pthread_create(&thread, NULL, stop_direct, &stop) == 0);
    TEST_ASSERT_(finished(&checkpoint.stop_pending),
                 "stop reached checkpoint before touching FIFO");

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(STATE(rig)->fifo_morse == NULL);
    __atomic_store_n(&checkpoint.release_stop, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(finished(&stop.done), "stop returns cleanly after close");
    pthread_join(thread, NULL);

    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(!__atomic_load_n(&checkpoint.timed_out, __ATOMIC_ACQUIRE));
    TEST_CHECK_(stop.stop_rc == -RIG_EINVAL,
                "stop after close returned %d", stop.stop_rc);
    TEST_CHECK_(__atomic_load_n(&stop_calls, __ATOMIC_ACQUIRE) == 0,
                "backend stop_morse must not run on a closed rig");

    /* Confirm morse_stop_pending balanced back to 0 so reopen+send works. */
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_CHECK(sent_equals("E"));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

struct wait_run
{
    RIG *rig;
    vfo_t vfo;
    int wait_rc;
    int done;
};

static void *wait_morse_worker(void *arg)
{
    struct wait_run *run = arg;

    run->wait_rc = rig_wait_morse(run->rig, run->vfo);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int wait_for_ptt_polls(int min_polls)
{
    int64_t deadline = rig_monotonic_ms() + 5000;

    while (__atomic_load_n(&stub_ptt_polls, __ATOMIC_ACQUIRE) < min_polls
            && rig_monotonic_ms() < deadline)
    {
        hl_usleep(10 * 1000);
    }

    return __atomic_load_n(&stub_ptt_polls, __ATOMIC_ACQUIRE) >= min_polls;
}

static void test_wait_morse_allows_competing_api_and_stop(void)
{
    struct wait_run wait = { .vfo = RIG_VFO_CURR };
    pthread_t thread;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    RIG *rig;

    morse_caps.ptt_type = RIG_PTT_RIG;
    morse_caps.get_ptt = stub_get_ptt;
    rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    __atomic_store_n(&stub_ptt_on, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&stub_stop_clears_ptt, 1, __ATOMIC_RELEASE);
    wait.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, wait_morse_worker, &wait) == 0);
    TEST_ASSERT_(wait_for_ptt_polls(1),
                 "rig_wait_morse() started polling PTT");
    TEST_CHECK_(!__atomic_load_n(&wait.done, __ATOMIC_ACQUIRE),
                "rig_wait_morse() is still waiting while PTT is on");

    /* Competing locked API calls and rig_stop_morse() must not stall behind
     * the PTT wait loop. */
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) == RIG_OK);
    TEST_CHECK(mode == RIG_MODE_CW);
    TEST_CHECK(rig_stop_morse(rig, RIG_VFO_CURR) == RIG_OK);

    TEST_ASSERT_(finished(&wait.done),
                 "rig_wait_morse() returns once stop drops PTT");
    pthread_join(thread, NULL);
    TEST_CHECK(wait.wait_rc == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_wait_morse_alternate_vfo_restores_and_allows_competing_api(
    void)
{
    struct wait_run wait = { .vfo = RIG_VFO_B };
    pthread_t thread;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    RIG *rig;

    morse_caps.ptt_type = RIG_PTT_RIG;
    morse_caps.targetable_vfo = 0;
    morse_caps.get_ptt = stub_get_ptt;
    rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    __atomic_store_n(&stub_active_vfo, RIG_VFO_A, __ATOMIC_RELEASE);

    __atomic_store_n(&stub_ptt_on, 1, __ATOMIC_RELEASE);
    wait.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, wait_morse_worker, &wait) == 0);
    TEST_ASSERT_(wait_for_ptt_polls(2),
                 "alternate-VFO wait polled PTT on VFO B");
    TEST_CHECK_(__atomic_load_n(&stub_ptt_seen_vfo, __ATOMIC_ACQUIRE)
                == RIG_VFO_B,
                "PTT was polled while switched to VFO B");

    /* A competing locked command runs between polls and must see VFO A
     * restored rather than left on VFO B. */
    TEST_CHECK(rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) == RIG_OK);
    TEST_CHECK_(__atomic_load_n(&stub_mode_seen_vfo, __ATOMIC_ACQUIRE)
                == RIG_VFO_A,
                "competing API observed restored VFO A");

    __atomic_store_n(&stub_ptt_on, 0, __ATOMIC_RELEASE);
    TEST_ASSERT_(finished(&wait.done), "alternate-VFO wait finishes");
    pthread_join(thread, NULL);
    TEST_CHECK(wait.wait_rc == RIG_OK);
    TEST_CHECK_(__atomic_load_n(&stub_active_vfo, __ATOMIC_ACQUIRE)
                == RIG_VFO_A,
                "VFO A is restored after rig_wait_morse()");
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_wait_morse_targetable_ptt_skips_vfo_switch(void)
{
    RIG *rig;

    morse_caps.ptt_type = RIG_PTT_RIG;
    morse_caps.targetable_vfo = RIG_TARGETABLE_PTT;
    morse_caps.get_ptt = stub_get_ptt;
    morse_caps.set_vfo = NULL;
    rig = open_test_rig();
    TEST_ASSERT(rig != NULL);
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    __atomic_store_n(&stub_ptt_on, 0, __ATOMIC_RELEASE);
    TEST_CHECK(rig_wait_morse(rig, RIG_VFO_B) == RIG_OK);
    TEST_CHECK_(__atomic_load_n(&stub_ptt_arg_vfo, __ATOMIC_ACQUIRE)
                == RIG_VFO_B,
                "targetable PTT passed VFO B directly to get_ptt");
    TEST_CHECK(vfo_call_count == 0);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_wait_morse_aborts_when_rig_closes(void)
{
    struct wait_run wait = { .vfo = RIG_VFO_CURR };
    struct close_run close_op = { 0 };
    pthread_t wait_thread;
    pthread_t close_thread;
    RIG *rig;

    morse_caps.ptt_type = RIG_PTT_RIG;
    morse_caps.get_ptt = stub_get_ptt;
    rig = open_test_rig();
    TEST_ASSERT(rig != NULL);

    __atomic_store_n(&stub_ptt_on, 1, __ATOMIC_RELEASE);
    wait.rig = rig;
    TEST_ASSERT(pthread_create(&wait_thread, NULL, wait_morse_worker, &wait)
                == 0);
    TEST_ASSERT_(wait_for_ptt_polls(1),
                 "rig_wait_morse() is actively polling PTT");

    close_op.rig = rig;
    TEST_ASSERT(pthread_create(&close_thread, NULL, close_rig, &close_op)
                == 0);
    TEST_ASSERT_(finished(&close_op.done),
                 "rig_close() completes without blocking on rig_wait_morse()");
    TEST_ASSERT_(finished(&wait.done),
                 "rig_wait_morse() aborts promptly on rig_close()");
    pthread_join(close_thread, NULL);
    pthread_join(wait_thread, NULL);

    TEST_CHECK(close_op.close_rc == RIG_OK);
    TEST_CHECK_(wait.wait_rc == -RIG_EINVAL,
                "rig_wait_morse() returned %d after close", wait.wait_rc);
    TEST_CHECK_(__atomic_load_n(&stub_ptt_after_close, __ATOMIC_ACQUIRE) == 0,
                "rig_wait_morse() did not poll PTT after backend close");
    rig_cleanup(rig);
}

static void test_direct_send_waiting_for_the_lock_after_close(void)
{
    struct morse_checkpoints checkpoint = { .hold_send = 1 };
    struct direct_send send = { .text = "E" };
    pthread_t thread;
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    send.rig = rig;
    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);

    TEST_ASSERT(pthread_create(&thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(finished(&checkpoint.before_send_lock),
                 "the send passed its mode query");
    TEST_CHECK(rig_close(rig) == RIG_OK);
    __atomic_store_n(&checkpoint.release_send, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(finished(&send.done), "the send returns after close");
    pthread_join(thread, NULL);

    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(!checkpoint.timed_out);
    TEST_CHECK(send.send_rc == -RIG_EINVAL);
    TEST_CHECK(stub_entered == 0);
    rig_cleanup(rig);
}

static void check_close_cancels_direct_send(int with_worker)
{
    struct direct_send send = { .vfo = RIG_VFO_CURR, .text = "TEST" };
    struct close_run close = { 0 };
    pthread_t send_thread, close_thread;
    RIG *rig;

    skip_init = !with_worker;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(morse_handler_is_running(STATE(rig)) == with_worker);

    if (with_worker)
    {
        rig_set_current_vfo_state(rig, RIG_VFO_A);
        send.vfo = RIG_VFO_B;
    }

    send.rig = close.rig = rig;
    stub_set_vfo_skips_hold = 1;
    stub_holds = 1;
    stub_holds_until_released = 1;
    stub_waits_for_abort = 1;
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(stub_is_waiting(), "a direct send holds the backend");
    TEST_CHECK(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 1);

    TEST_ASSERT(pthread_create(&close_thread, NULL, close_rig, &close) == 0);
    TEST_CHECK_(stop_requested(rig), "close requests cancellation");
    TEST_CHECK_(!__atomic_load_n(&close.done, __ATOMIC_ACQUIRE),
                "close waits for the active backend send");
    __atomic_store_n(&stub_release, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(finished(&close.done), "close finishes after releasing the send");
    TEST_ASSERT_(finished(&send.done), "the active send returns");
    pthread_join(close_thread, NULL);
    pthread_join(send_thread, NULL);

    TEST_CHECK(close.close_rc == RIG_OK);
    TEST_CHECK(send.send_rc == RIG_OK);
    TEST_CHECK_(close_saw_send_leave == 1, "the send left before backend close");
    TEST_CHECK(stub_entered == 1);
    TEST_CHECK(sent_equals(""));
    TEST_CHECK(!morse_handler_is_running(STATE(rig)));
    rig_cleanup(rig);
}

static void test_close_cancels_direct_send_without_worker(void)
{
    check_close_cancels_direct_send(0);
}

static void test_close_cancels_alternate_vfo_send_with_worker(void)
{
    check_close_cancels_direct_send(1);
}

/* A send to VFO B switches the rig there, which (as on Icom) makes B the
 * current VFO in the rig state until it switches back.  A second send to
 * B that looks meanwhile must not take B for the current VFO and queue
 * its text: the Morse thread would send it once the rig is back on A.
 * Whether B is current is decided under the rig lock instead. */
static void test_send_to_a_vfo_another_send_switched_to_goes_there(void)
{
    struct direct_send first = { 0 };
    struct direct_send second = { 0 };
    pthread_t first_thread, second_thread;
    RIG *rig = open_test_rig();
    int i;

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse != NULL);
    /* CW is cached on both VFOs, so the second send's mode query does not
     * wait for the rig lock the first send holds. */
    rig_set_current_vfo_state(rig, RIG_VFO_B);
    cache_cw_mode(rig);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    cache_cw_mode(rig);
    stub_set_vfo_moves_current = 1;
    stub_holds = 1;
    stub_holds_until_released = 1;

    first.rig = rig;
    first.vfo = RIG_VFO_B;
    first.text = "E";
    TEST_ASSERT(pthread_create(&first_thread, NULL, send_direct, &first) == 0);
    TEST_ASSERT_(stub_is_waiting(), "the first send is switching to VFO B");
    TEST_ASSERT(rig_get_current_vfo_state(rig) == RIG_VFO_B);

    second.rig = rig;
    second.vfo = RIG_VFO_B;
    second.text = "T";
    TEST_ASSERT(pthread_create(&second_thread, NULL, send_direct, &second) == 0);

    /* The old code queued the text at once; the new one waits for the rig
     * lock and decides then, which is right whenever it gets there. */
    for (i = 0; i < 20 && !__atomic_load_n(&second.done, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    release_stub();
    TEST_ASSERT_(finished(&first.done), "the first send returns within 5 s");
    TEST_ASSERT_(finished(&second.done), "the second send returns within 5 s");
    pthread_join(first_thread, NULL);
    pthread_join(second_thread, NULL);
    TEST_CHECK(first.send_rc == RIG_OK);
    TEST_CHECK(second.send_rc == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);

    TEST_CHECK(sent_equals("ET"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK_(send_calls == 2 && sent_on[0] == RIG_VFO_B
                && sent_on[1] == RIG_VFO_B,
                "both texts went out on VFO B (%s, %s)",
                rig_strvfo(sent_on[0]), rig_strvfo(sent_on[1]));
    rig_cleanup(rig);
}

/* A text the filter empties has nothing to send to the other VFO, so the
 * rig is not switched there and back for it. */
static void test_direct_send_of_nothing_leaves_the_vfo_alone(void)
{
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_B, "\r\n") == RIG_OK);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_B, "") == RIG_OK);
    TEST_CHECK_(vfo_call_count == 0, "%d VFO switches", vfo_call_count);
    TEST_CHECK(sent_equals(""));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* Waits up to 3 s for the stub's mode query to be holding. */
static int get_mode_is_waiting(void)
{
    int i;

    for (i = 0; i < 300
            && !__atomic_load_n(&stub_get_mode_waiting, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    return __atomic_load_n(&stub_get_mode_waiting, __ATOMIC_ACQUIRE);
}

/* Sends text to vfo while the stub's mode query, uncached, holds until a
 * stop has been requested.  The send was issued before the stop, so it
 * must be dropped once the mode is known, however long the query took. */
static void send_stopped_during_the_mode_query(RIG *rig, vfo_t vfo)
{
    struct direct_send send = { 0 };
    struct stop_run stop = { 0 };
    pthread_t send_thread, stop_thread;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    __atomic_store_n(&stub_get_mode_waits_for_stop, 1, __ATOMIC_RELEASE);

    send.rig = rig;
    send.vfo = vfo;
    send.text = "E";
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(get_mode_is_waiting(), "the send is in its mode query");
    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);

    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    TEST_ASSERT_(finished(&send.done), "the send returns within 5 s");
    pthread_join(send_thread, NULL);
    pthread_join(stop_thread, NULL);
    __atomic_store_n(&stub_get_mode_waits_for_stop, 0, __ATOMIC_RELEASE);
    TEST_CHECK(stop.stop_rc == RIG_OK);
    TEST_CHECK(send.send_rc == RIG_OK);
}

/* A send to another VFO is stopped while it asks for the mode.  It has
 * nothing to send once it gets the lock, so it must not switch the rig
 * to that VFO and back either. */
static void test_direct_send_stopped_before_the_lock_leaves_the_vfo_alone(void)
{
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    send_stopped_during_the_mode_query(rig, RIG_VFO_B);
    TEST_CHECK_(vfo_call_count == 0, "%d VFO switches", vfo_call_count);
    TEST_CHECK(sent_equals(""));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* The same for text bound for the queue: the stop has already emptied it,
 * so the text must not be queued after it.  The close would send it. */
static void test_queued_send_stopped_during_the_mode_query_is_dropped(void)
{
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse != NULL);
    send_stopped_during_the_mode_query(rig, RIG_VFO_NONE);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(sent_equals(""));
    TEST_MSG("sent: \"%s\"", sent);
    rig_cleanup(rig);
}

/* The Morse thread's send fails hard (-RIG_EINVAL), which makes it empty
 * the queue.  A stop came first, though: it already emptied the queue,
 * and the text queued since belongs to a send issued after the stop.
 * The failure must leave that text alone. */
static void test_failed_send_keeps_text_queued_after_a_stop(void)
{
    struct stop_run stop = { 0 };
    pthread_t stop_thread;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    cache_cw_mode(rig);
    stub_holds = 1;
    stub_holds_until_released = 1;
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    TEST_ASSERT_(stub_is_waiting(), "the Morse thread is sending");

    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);
    TEST_ASSERT_(stop_requested(rig), "the stop is waiting for the rig lock");
    TEST_ASSERT(rig_send_morse(rig, RIG_VFO_CURR, "T") == RIG_OK);

    __atomic_store_n(&stub_next_send_rc, -RIG_EINVAL, __ATOMIC_RELEASE);
    release_stub();
    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    pthread_join(stop_thread, NULL);
    TEST_CHECK(stop.stop_rc == RIG_OK);

    wait_until_sent("T");
    TEST_CHECK_(sent_equals("T"), "the text queued after the stop went out");
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

struct locked_send
{
    RIG *rig;
    int holding;    /* the thread holds the rig lock */
    int go;         /* the test lets it send */
    int send_rc;
    int done;
};

/* Holds the rig lock with rig_lock() around a direct send, as an
 * application may to keep a sequence of calls together. */
static void *send_under_the_rig_lock(void *arg)
{
    struct locked_send *run = arg;
    int i;

    rig_lock(run->rig, 1);
    __atomic_store_n(&run->holding, 1, __ATOMIC_RELEASE);

    for (i = 0; i < 500 && !__atomic_load_n(&run->go, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    run->send_rc = rig_send_morse(run->rig, RIG_VFO_CURR, "E");
    rig_lock(run->rig, 0);
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* An application holds the rig lock while a stop waits for it, then sends.
 * rig_lock() is recursive, so giving back the send's own hold on the lock
 * does not let the stop in: the send must fail, so that the application
 * can let go of the lock and retry, rather than wait for the stop for
 * good. */
static void test_send_under_an_outer_rig_lock_does_not_wait_for_a_stop(void)
{
    struct locked_send send = { 0 };
    struct stop_run stop = { 0 };
    pthread_t send_thread, stop_thread;
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    cache_cw_mode(rig);

    send.rig = rig;
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_under_the_rig_lock,
                               &send) == 0);
    TEST_ASSERT_(finished(&send.holding), "the application holds the rig lock");
    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);
    TEST_ASSERT_(stop_requested(rig), "the stop is waiting for the rig lock");
    __atomic_store_n(&send.go, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(finished(&send.done), "the send returns within 5 s");
    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    pthread_join(send_thread, NULL);
    pthread_join(stop_thread, NULL);
    TEST_CHECK_(send.send_rc == -RIG_BUSBUSY, "the send returned %d", send.send_rc);
    TEST_CHECK(stop.stop_rc == RIG_OK);
    TEST_CHECK(sent_equals(""));

    /* Once nobody holds the lock, the retry goes out. */
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    TEST_CHECK(sent_equals("E"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static void test_stop_reaches_a_direct_send_without_a_queue(void)
{
    struct direct_send send = { 0 };
    struct stop_run stop = { 0 };
    pthread_t send_thread, stop_thread;
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse == NULL);

    /* A direct send holds the rig lock while the backend waits on the
     * radio; rig_stop_morse() needs that lock, so the wait must see the
     * stop without a queue to carry it.  Both run on their own threads:
     * a stop that queues behind the send for good would otherwise hang
     * the test instead of failing it. */
    stub_holds = 1;
    stub_waits_for_abort = 1;
    send.rig = rig;
    send.text = "E";
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(stub_is_waiting(), "the backend is waiting on the radio");
    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);

    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    TEST_ASSERT_(finished(&send.done), "the send returns within 5 s of the stop");
    stub_waits_for_abort = 0;
    pthread_join(send_thread, NULL);
    pthread_join(stop_thread, NULL);
    TEST_CHECK(stop.stop_rc == RIG_OK);
    TEST_CHECK(send.send_rc == RIG_OK);
    TEST_CHECK(sent_equals(""));
    /* The next send supersedes the stop. */
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "T") == RIG_OK);
    TEST_CHECK(sent_equals("T"));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* The TS-480 and TS-2000 send Morse but have no stop_morse.  A send that
 * waits on the radio there must still see rig_stop_morse(), which then
 * reports that the rig has no stop of its own. */
static void test_stop_reaches_a_send_on_a_rig_without_a_backend_stop(void)
{
    struct direct_send send = { 0 };
    struct stop_run stop = { 0 };
    pthread_t send_thread, stop_thread;
    RIG *rig;

    skip_init = 1;
    rig = open_test_rig();
    skip_init = 0;
    TEST_ASSERT(rig != NULL);
    morse_caps.stop_morse = NULL;

    stub_holds = 1;
    stub_waits_for_abort = 1;
    send.rig = rig;
    send.text = "E";
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_direct, &send) == 0);
    TEST_ASSERT_(stub_is_waiting(), "the backend is waiting on the radio");
    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);

    TEST_ASSERT_(finished(&send.done), "the send returns within 5 s of the stop");
    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    stub_waits_for_abort = 0;
    pthread_join(send_thread, NULL);
    pthread_join(stop_thread, NULL);
    morse_caps.stop_morse = stub_stop_morse;
    TEST_CHECK(send.send_rc == RIG_OK);
    TEST_CHECK_(stop.stop_rc == -RIG_ENAVAIL, "the stop returned %d", stop.stop_rc);
    TEST_CHECK(sent_equals(""));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* rig_stop_morse() counts itself pending before anything else, then
 * empties the queue under the queue's mutex and waits for the rig lock.
 * The test holds that mutex, which keeps the stop pending, and sends to
 * another VFO, which bypasses the queue and finds the rig lock free.
 * That send must stay out of the backend until the stop has run: there
 * it could wait on the radio for good with the stop waiting for the lock.
 * Once the stop has run, the send, issued before it, is dropped. */
static void test_a_later_send_does_not_get_ahead_of_a_stop(void)
{
    struct morse_checkpoints checkpoint = { 0 };
    struct direct_send send = { 0 };
    struct stop_run stop = { 0 };
    pthread_t send_thread, stop_thread;
    FIFO_RIG *fifo;
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    fifo = STATE(rig)->fifo_morse;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    rig_set_morse_checkpoint(rig, record_morse_checkpoint, &checkpoint);
    pthread_mutex_lock(&fifo->mutex);
    stop.rig = rig;
    TEST_ASSERT(pthread_create(&stop_thread, NULL, stop_direct, &stop) == 0);
    TEST_CHECK_(finished(&checkpoint.stop_pending), "the stop is pending");
    send.rig = rig;
    send.vfo = RIG_VFO_B;
    send.text = "T";
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_direct, &send) == 0);

    TEST_CHECK_(finished(&checkpoint.send_waiting), "the send yielded to the stop");
    TEST_CHECK_(__atomic_load_n(&stub_entered, __ATOMIC_ACQUIRE) == 0,
                "the send stays out of the backend while the stop is pending");
    pthread_mutex_unlock(&fifo->mutex);

    TEST_ASSERT_(finished(&stop.done), "the stop returns within 5 s");
    TEST_ASSERT_(finished(&send.done), "the send returns within 5 s");
    pthread_join(stop_thread, NULL);
    pthread_join(send_thread, NULL);
    rig_set_morse_checkpoint(rig, NULL, NULL);
    TEST_CHECK(stop.stop_rc == RIG_OK);
    TEST_CHECK(send.send_rc == RIG_OK);
    TEST_CHECK_(stop_calls == 1, "the backend stop ran %d times", stop_calls);
    TEST_CHECK_(sent_equals(""), "the send issued before the stop was dropped");
    TEST_CHECK_(vfo_call_count == 0, "the cancelled send did not switch VFO");
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

/* skip_init is one variable for all rigs: an application may set it for
 * another handle and then close a rig whose Morse thread runs.  rig_close()
 * must stop that thread whatever skip_init says, or rig_cleanup() frees the
 * state it uses. */
static void test_close_with_skip_init_stops_the_morse_thread(void)
{
    RIG *rig = open_test_rig();
    int status;

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(morse_handler_is_running(STATE(rig)));

    skip_init = 1;
    status = rig_close(rig);
    skip_init = 0;

    TEST_CHECK(status == RIG_OK);
    /* Fatal: rig_cleanup() would free what a remaining thread uses. */
    TEST_ASSERT_(!morse_handler_is_running(STATE(rig))
                 && STATE(rig)->morse_data_handler_priv_data == NULL,
                 "the Morse thread still runs after rig_close()");
    TEST_CHECK(STATE(rig)->fifo_morse == NULL);
    rig_cleanup(rig);
}

static void test_skip_init_sends_without_a_queue(void)
{
    RIG *rig;

    /* skip_init: rig_open() starts no Morse thread and makes no queue. */
    skip_init = 1;
    rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->fifo_morse == NULL);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    TEST_CHECK(sent_equals("E"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_stop_morse(rig, RIG_VFO_CURR) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    skip_init = 0;
    rig_cleanup(rig);
}

/* A second rig_open() on an open rig fails and closes it, so that the next
 * rig_open() starts over (as test_asyncio checks for the reader).  The
 * Morse thread of the first open must stop with it: left running, it would
 * use state that rig_cleanup() frees, since rig_close() then finds the rig
 * closed and stops nothing. */
static void test_second_open_closes_the_rig_and_its_morse_thread(void)
{
    RIG *rig = open_test_rig();

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(STATE(rig)->morse_data_handler_priv_data != NULL);
    TEST_CHECK(rig_open(rig) == -RIG_EINVAL);
    TEST_CHECK_(STATE(rig)->comm_state == 0, "the second open closes the rig");
    TEST_CHECK_(STATE(rig)->morse_data_handler_priv_data == NULL
                && STATE(rig)->fifo_morse == NULL,
                "the first open's Morse thread stopped with it");
    TEST_CHECK(rig_close(rig) == -RIG_EINVAL);

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_CHECK(sent_equals("E"));
    TEST_MSG("sent: \"%s\"", sent);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

static int failing_thread_starts;

/* Refuses to start a thread, as pthread_create() may when the system has
 * none to spare, and counts the refusals. */
static int failing_thread_start(pthread_t *thread, void *(*routine)(void *),
                                void *arg)
{
    (void) thread;
    (void) routine;
    (void) arg;
    __atomic_add_fetch(&failing_thread_starts, 1, __ATOMIC_ACQ_REL);
    return EAGAIN;
}

/* Opens rig with handler threads that cannot start.  The open must fail
 * there, at the Morse thread (the test rig has no async reader), and not
 * earlier on something else. */
static void open_failing_at_the_thread_start(RIG *rig)
{
    int rc;

    __atomic_store_n(&failing_thread_starts, 0, __ATOMIC_RELEASE);
    rc = rig_open_with_thread_start(rig, failing_thread_start);
    TEST_CHECK_(rc == -RIG_EINTERNAL, "the open failed with %d", rc);
    TEST_CHECK_(__atomic_load_n(&failing_thread_starts, __ATOMIC_ACQUIRE) == 1,
                "the open reached the thread start (%d starts)",
                __atomic_load_n(&failing_thread_starts, __ATOMIC_ACQUIRE));
}

#ifdef _WIN32

/* Async data is off for this model, so the Morse thread is the only handler
 * rig_open() starts, well after the port is open. */
static void test_open_that_fails_late_closes_what_it_opened(void)
{
    RIG *rig = open_test_rig();

    /* Registers the model. */
    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);

    rig = rig_init(TEST_MORSE_MODEL);
    TEST_ASSERT(rig != NULL);
    STATE(rig)->poll_interval = 0;
    open_failing_at_the_thread_start(rig);
    TEST_CHECK_(STATE(rig)->comm_state == 0,
                "a failed open leaves the rig closed");
    /* The same handle must be usable again without a rig_close(). */
    TEST_CHECK_(rig_open(rig) == RIG_OK, "the open can be retried");
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_CHECK(sent_equals("E"));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}

#else

/* A model with everything a late failure has to undo: a rig port (TCP to
 * a listener here), a DCD port of its own (a pseudo-terminal), a backend
 * open that publishes stream session caps, and a CAT retry count. */
#define TEST_PORT_MODEL RIG_MAKE_MODEL(RIG_DUMMY, 997)

static int port_rig_open(RIG *rig)
{
    struct rig_stream_caps session =
    {
        .type = RIG_STREAM_TYPE_AUDIO_RX,
        .formats = RIG_STREAM_FORMAT_PCM_S16,
        .sample_rates = { 48000, 0 },
        .channels = { 1, 0 },
        .max_streams = 1,
    };

    return stream_set_session_caps(rig, &session, 1);
}

static struct rig_caps port_caps =
{
    .rig_model = TEST_PORT_MODEL,
    .model_name = "Morse port test",
    .mfg_name = "Hamlib",
    .version = "1",
    .copyright = "LGPL",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NETWORK,
    .timeout = 200,
    .retry = 2,
    .rig_open = port_rig_open,
    .get_mode = stub_get_mode,
    .send_morse = stub_send_morse,
    .stop_morse = stub_stop_morse,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS,
};

static int listen_on_loopback(int *port)
{
    struct sockaddr_in addr = { 0 };
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (fd < 0 || bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0
            || listen(fd, 2) != 0
            || getsockname(fd, (struct sockaddr *) &addr, &len) != 0)
    {
        return -1;
    }

    *port = ntohs(addr.sin_port);
    return fd;
}

static int readable_within(int fd, int ms)
{
    struct timeval timeout = { ms / 1000, (ms % 1000) * 1000 };
    fd_set fds;

    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    return select(fd + 1, &fds, NULL, NULL, &timeout) == 1;
}

static int accept_within(int listener, int ms)
{
    return readable_within(listener, ms) ? accept(listener, NULL, NULL) : -1;
}

/* Whether the other end closed the connection. */
static int peer_closed(int fd, int ms)
{
    char c;

    return readable_within(fd, ms) && read(fd, &c, 1) == 0;
}

/* Opens a pty for the DCD port and points the port at its slave.  Each
 * open needs a pty of its own: ser_open() sets TIOCEXCL on the slave,
 * which stays set while the master is open, so a non-root process cannot
 * open the same slave again. */
static int dcd_on_a_new_pty(RIG *rig)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    const char *slave;

    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0
            || (slave = ptsname(master)) == NULL)
    {
        if (master >= 0)
        {
            close(master);
        }

        return -1;
    }

    snprintf(DCDPORT(rig)->pathname, sizeof(DCDPORT(rig)->pathname), "%s", slave);
    return master;
}

/* The two lowest free descriptors; a leaked one moves them up. */
static void lowest_free_fds(int out[2])
{
    out[0] = dup(0);
    out[1] = dup(0);
    close(out[0]);
    close(out[1]);
}

/* Async data is off for this model, so the Morse thread is the only handler
 * rig_open() starts, well after the ports are open and the backend has
 * initialized.  Everything acquired by then must be released, and the same
 * handle must open again without a rig_close(). */
static void test_open_that_fails_late_closes_what_it_opened(void)
{
    static int registered;
    int listener, port = 0, master, conn;
    int before[2], after[2];
    RIG *rig;

    if (!registered)
    {
        TEST_ASSERT(rig_register(&port_caps) == RIG_OK);
        registered = 1;
    }

    listener = listen_on_loopback(&port);
    TEST_ASSERT(listener >= 0);

    forget_sent();
    rig = rig_init(TEST_PORT_MODEL);
    TEST_ASSERT(rig != NULL);
    STATE(rig)->poll_interval = 0;
    snprintf(RIGPORT(rig)->pathname, sizeof(RIGPORT(rig)->pathname),
             "127.0.0.1:%d", port);
    DCDPORT(rig)->type.dcd = RIG_DCD_SERIAL_DSR;
    master = dcd_on_a_new_pty(rig);
    TEST_ASSERT(master >= 0);
    DCDPORT(rig)->parm.serial.rate = 9600;
    DCDPORT(rig)->parm.serial.data_bits = 8;
    DCDPORT(rig)->parm.serial.stop_bits = 1;
    DCDPORT(rig)->parm.serial.parity = RIG_PARITY_NONE;
    DCDPORT(rig)->parm.serial.handshake = RIG_HANDSHAKE_NONE;

    lowest_free_fds(before);
    open_failing_at_the_thread_start(rig);
    conn = accept_within(listener, 1000);
    TEST_ASSERT_(conn >= 0, "the open connected to the rig port");

    TEST_CHECK_(STATE(rig)->comm_state == 0, "a failed open leaves the rig closed");
    TEST_CHECK_(peer_closed(conn, 1000), "the rig port connection was closed");
    TEST_CHECK_(RIGPORT(rig)->fd == -1, "the rig port is closed (fd %d)",
                RIGPORT(rig)->fd);
    TEST_CHECK_(DCDPORT(rig)->fd == -1, "the DCD port is closed (fd %d)",
                DCDPORT(rig)->fd);
    close(conn);
    lowest_free_fds(after);
    TEST_CHECK_(after[0] == before[0] && after[1] == before[1],
                "no descriptor leaked (lowest free were %d,%d, now %d,%d)",
                before[0], before[1], after[0], after[1]);
    TEST_CHECK_(STATE(rig)->stream_state == NULL,
                "the backend's stream state is gone");
    TEST_CHECK_(RIGPORT(rig)->retry == port_caps.retry,
                "the CAT retry count is restored (%d)", RIGPORT(rig)->retry);

    close(master);
    master = dcd_on_a_new_pty(rig);
    TEST_ASSERT(master >= 0);
    TEST_CHECK_(rig_open(rig) == RIG_OK, "the open can be retried");
    conn = accept_within(listener, 1000);
    TEST_ASSERT_(conn >= 0, "the retry connected to the rig port");
    TEST_CHECK_(DCDPORT(rig)->fd >= 0, "the retry opened the DCD port");
    TEST_CHECK(rig_send_morse(rig, RIG_VFO_CURR, "E") == RIG_OK);
    wait_until_sent("E");
    TEST_CHECK(sent_equals("E"));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK_(peer_closed(conn, 1000), "rig_close() closed the rig port");
    close(conn);
    lowest_free_fds(after);
    TEST_CHECK_(after[0] == before[0] && after[1] == before[1],
                "rig_close() released every descriptor (%d,%d vs %d,%d)",
                before[0], before[1], after[0], after[1]);
    rig_cleanup(rig);
    close(master);
    close(listener);
}

#endif

TEST_LIST =
{
    { "text_queued_before_the_thread_runs_is_sent",
      test_text_queued_before_the_thread_runs_is_sent },
    { "text_longer_than_the_queue_is_refused",
      test_text_longer_than_the_queue_is_refused },
    { "queue_works_after_a_refused_text", test_queue_works_after_a_refused_text },
    { "receiver_mode_is_checked_at_dispatch",
      test_receiver_mode_is_checked_at_dispatch },
    { "uncertain_morse_delivery", test_uncertain_morse_delivery },
    { "text_emptied_before_it_is_taken_is_not_sent",
      test_text_emptied_before_it_is_taken_is_not_sent },
    { "stop_waits_until_the_queue_is_free",
      test_stop_waits_until_the_queue_is_free },
    { "close_while_sending_releases_the_rig_lock",
      test_close_while_sending_releases_the_rig_lock },
    { "close_cancels_direct_send_without_worker",
      test_close_cancels_direct_send_without_worker },
    { "close_cancels_alternate_vfo_send_with_worker",
      test_close_cancels_alternate_vfo_send_with_worker },
    { "direct_send_waiting_for_the_lock_after_close",
      test_direct_send_waiting_for_the_lock_after_close },
    { "queued_send_racing_close_is_rejected_and_reopen_is_clean",
      test_queued_send_racing_close_is_rejected_and_reopen_is_clean },
    { "queued_send_during_close_drain_is_rejected",
      test_queued_send_during_close_drain_is_rejected },
    { "named_same_vfo_send_racing_close_is_rejected",
      test_named_same_vfo_send_racing_close_is_rejected },
    { "stop_morse_racing_close_skips_freed_fifo_and_closed_backend",
      test_stop_morse_racing_close_skips_freed_fifo_and_closed_backend },
    { "wait_morse_allows_competing_api_and_stop",
      test_wait_morse_allows_competing_api_and_stop },
    { "wait_morse_alternate_vfo_restores_and_allows_competing_api",
      test_wait_morse_alternate_vfo_restores_and_allows_competing_api },
    { "wait_morse_targetable_ptt_skips_vfo_switch",
      test_wait_morse_targetable_ptt_skips_vfo_switch },
    { "wait_morse_aborts_when_rig_closes",
      test_wait_morse_aborts_when_rig_closes },
    { "close_sends_text_queued_just_before_it",
      test_close_sends_text_queued_just_before_it },
    { "close_returns_when_the_radio_takes_no_more_text",
      test_close_returns_when_the_radio_takes_no_more_text },
    { "text_taken_before_close_gives_up_is_not_sent",
      test_text_taken_before_close_gives_up_is_not_sent },
    { "text_taken_before_a_stop_is_not_sent",
      test_text_taken_before_a_stop_is_not_sent },
    { "skip_init_sends_without_a_queue", test_skip_init_sends_without_a_queue },
    {
        "close_with_skip_init_stops_the_morse_thread",
        test_close_with_skip_init_stops_the_morse_thread
    },
    { "direct_send_honors_the_backend_chunk_size",
      test_direct_send_honors_the_backend_chunk_size },
    { "text_never_ends_in_a_lone_character",
      test_text_never_ends_in_a_lone_character },
    { "direct_send_drops_what_the_queue_drops",
      test_direct_send_drops_what_the_queue_drops },
    { "direct_send_to_another_vfo_is_chunked_under_the_lock",
      test_direct_send_to_another_vfo_is_chunked_under_the_lock },
    { "direct_send_to_a_vfo_the_rig_refuses",
      test_direct_send_to_a_vfo_the_rig_refuses },
    { "direct_send_after_the_vfo_changed_on_a_rig_without_set_vfo",
      test_direct_send_after_the_vfo_changed_on_a_rig_without_set_vfo },
    { "direct_send_of_nothing_leaves_the_vfo_alone",
      test_direct_send_of_nothing_leaves_the_vfo_alone },
    { "direct_send_stopped_before_the_lock_leaves_the_vfo_alone",
      test_direct_send_stopped_before_the_lock_leaves_the_vfo_alone },
    { "queued_send_stopped_during_the_mode_query_is_dropped",
      test_queued_send_stopped_during_the_mode_query_is_dropped },
    { "send_to_a_vfo_another_send_switched_to_goes_there",
      test_send_to_a_vfo_another_send_switched_to_goes_there },
    { "send_under_an_outer_rig_lock_does_not_wait_for_a_stop",
      test_send_under_an_outer_rig_lock_does_not_wait_for_a_stop },
    { "failed_send_keeps_text_queued_after_a_stop",
      test_failed_send_keeps_text_queued_after_a_stop },
    { "stop_reaches_a_direct_send_without_a_queue",
      test_stop_reaches_a_direct_send_without_a_queue },
    { "stop_reaches_a_send_on_a_rig_without_a_backend_stop",
      test_stop_reaches_a_send_on_a_rig_without_a_backend_stop },
    { "a_later_send_does_not_get_ahead_of_a_stop",
      test_a_later_send_does_not_get_ahead_of_a_stop },
    { "second_open_closes_the_rig_and_its_morse_thread",
      test_second_open_closes_the_rig_and_its_morse_thread },
    { "open_that_fails_late_closes_what_it_opened",
      test_open_that_fails_late_closes_what_it_opened },
    { NULL, NULL }
};
