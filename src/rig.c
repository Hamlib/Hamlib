/*
 *  Hamlib Interface - main file
 *  Copyright (c) 2021 by Mikael Nousiainen
 *  Copyright (c) 2000-2012 by Stephane Fillod
 *  Copyright (c) 2000-2003 by Frank Singleton
 *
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

/**
 * \file src/rig.c
 * \brief Ham Radio Control Libraries interface
 * \author Stephane Fillod
 * \author Frank Singleton
 * \date 2000-2012
 *
 * Hamlib provides a user-callable API, a set of "front-end" routines that
 * call rig-specific "back-end" routines which actually communicate with
 * the physical rig.
 */

/**
 * \page rig Rig (radio) interface
 *
 * For us, a "rig" is an item of general remote controllable radio equipment.
 * Generally, there are a VFO settings, gain controls, etc.
 */

/**
 * \example ../tests/testrig.c
 */

/**
 * \addtogroup rig
 * @{
 */

#include "hamlib/config.h"
#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "fifo.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>

#include "mutex.h"
#include "serial.h"
#include "parallel.h"
#include "network.h"
#include "event.h"
#include "cm108.h"
#include "gpio.h"
#include "misc.h"
#include "sprintflst.h"
#include "hamlibdatetime.h"
#include "cache.h"
#include "stream.h"
#include "rig_internal.h"
#include "iofunc.h"

/**
 * \brief Hamlib short license name
 */
const char *hamlib_license = "LGPL";

/*
 * Careful: The hamlib 1.2 ABI implicitly specifies a size of 21 bytes for
 * the hamlib_version string.  Changing the size provokes a warning from the
 * dynamic loader.
 *
 * TODO: Remove and replace by hamlib_version2 for Hamlib 5.
 */

//! @cond Doxygen_Suppress
const char hamlib_version[21] = "Hamlib " PACKAGE_VERSION;

#if INTPTR_MAX == INT128_MAX
#define ARCHBITS "128-bit"
#elif INTPTR_MAX == INT64_MAX
#define ARCHBITS "64-bit"
#else
#define ARCHBITS "32-bit"
#endif
//! @endcond

/**
 * \brief Hamlib version string.
 *
 * The version number has the format x.y.z where:
 * - *x* is a major version that indicates API/ABI changes from prior major versions
 * - *y* is a minor version that indicates new device support
 * - *z* is a point version that indicates bug fixes only
 * - `PACKAGE_VERSION` is set in `configure.ac`.
 * - `HAMLIBDATETIME` is generated at build time.
 * - `ARCHBITS` is derived from tests of the build platform.
 */
const char *hamlib_version2 = "Hamlib " PACKAGE_VERSION " " HAMLIBDATETIME " " ARCHBITS;

HAMLIB_EXPORT_VAR(int) cookie_use;
HAMLIB_EXPORT_VAR(int) skip_init;
HAMLIB_EXPORT_VAR(int) lock_mode; // for use by rigctld
HAMLIB_EXPORT_VAR(powerstat_t)
rig_powerstat; // for use by both rigctld and rigctl

struct rig_caps caps_test;

/**
 * \brief Hamlib copyright notice
 */
const char *hamlib_copyright2 =
    "Copyright (C) 2000-2012 Stephane Fillod\n"
    "Copyright (C) 2000-2003 Frank Singleton\n"
    "Copyright (C) 2014-2025 Michael Black W9MDB\n"
    "This is free software; see the source for copying conditions.  There is NO\n"
    "warranty; not even for MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.";

//! @cond Doxygen_Suppress
const char hamlib_copyright[231] = /* hamlib 1.2 ABI specifies 231 bytes */
    "Copyright (C) 2000-2012 Stephane Fillod\n"
    "Copyright (C) 2000-2003 Frank Singleton\n"
    "This is free software; see the source for copying conditions.  There is NO\n"
    "warranty; not even for MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.";
//! @endcond


//! @cond Doxygen_Suppress
#if defined(WIN32) && !defined(__CYGWIN__)
#  define DEFAULT_SERIAL_PORT "\\\\.\\COM1"
#elif BSD
#  define DEFAULT_SERIAL_PORT "/dev/cuaa0"
#elif MACOSX
#  define DEFAULT_SERIAL_PORT "/dev/cu.usbserial"
#else
#  define DEFAULT_SERIAL_PORT "/dev/ttyS0"
#endif

#if defined(WIN32)
#  define DEFAULT_PARALLEL_PORT "\\\\.\\$VDMLPT1"
#elif defined(HAVE_DEV_PPBUS_PPI_H)
#  define DEFAULT_PARALLEL_PORT "/dev/ppi0"
#else
#  define DEFAULT_PARALLEL_PORT "/dev/parport0"
#endif

#if defined(WIN32) && !defined(__CYGWIN__)
#  define DEFAULT_CM108_PORT "fixme"
#elif BSD
#  define DEFAULT_CM108_PORT "fixme"
#else
#  define DEFAULT_CM108_PORT "/dev/hidraw0"
#endif

#define DEFAULT_TUNER_CONTROL_PATHNAME "hamlib_tuner_control"

#if defined(WIN32) && !defined(__CYGWIN__)
/* FIXME: Determine correct GPIO bit number for W32 using MinGW. */
#  define DEFAULT_CM108_PTT_BITNUM 2
#elif BSD
/* FIXME: Determine correct GPIO bit number for *BSD. */
#  define DEFAULT_CM108_PTT_BITNUM 2
#else
#  define DEFAULT_CM108_PTT_BITNUM 2
#endif

#define DEFAULT_GPIO_PORT "0"

#define CHECK_RIG_ARG(r) (!(r) || !(r)->caps \
                          || !__atomic_load_n(&STATE((r))->comm_state, \
                                              __ATOMIC_ACQUIRE))
#define CHECK_RIG_CAPS(r) (!(r) || !(r)->caps)

#define ICOM_EXCEPTIONS (rig->caps->rig_model == RIG_MODEL_IC9700 || rig->caps->rig_model == RIG_MODEL_IC9100 || rig->caps->rig_model == RIG_MODEL_IC910)

// Rig lock for all front side thread control
#define LOCK(n) rig_lock(rig,n)

static bool is_smartsdr_slice(rig_model_t model)
{
    return model >= RIG_MODEL_SMARTSDR_A && model <= RIG_MODEL_SMARTSDR_H;
}

static bool morse_busy_load(const struct rig_state *rs)
{
    return __atomic_load_n(&rs->morse_busy, __ATOMIC_RELAXED);
}

static void morse_busy_store(struct rig_state *rs, bool busy)
{
    // The busy hint does not publish any other state, so relaxed ordering is sufficient.
    __atomic_store_n(&rs->morse_busy, busy, __ATOMIC_RELAXED);
}

/* Per-rig bookkeeping of the core, kept out of the installed headers */
struct rig_private
{
    int no_get_vfo;     /* the backend found that this rig lacks get_vfo */
    /* Main and Sub each have a VFO A and a VFO B; set by rig_init only */
    int independent_main_sub_vfos;
    rig_passive_status_t passive_status;
    rig_vfo_prepare_t vfo_prepare;
    rig_vfo_finish_t vfo_finish;
    setting_t global_funcs;
    rig_raw_prepare_t raw_prepare;
    rig_raw_complete_t raw_complete;
    /* Morse cancellation.  Every stop counts up morse_stop_seq.  A send
     * takes the count when it is issued, before it waits for the rig lock
     * (the Morse thread: together with the text it takes from the queue),
     * and stores it in morse_send_seq once it holds the lock.  A send
     * whose count is behind has been stopped, whether the stop came while
     * it waited for the lock or while it talks to the radio, and a later
     * send cannot hide that stop: it stores its own count only once the
     * stopped send has released the lock. */
    int morse_stop_seq;
    int morse_send_seq;
    /* Stops and closes waiting for exclusive access to the backend.
     * A send yields the API lock while a stop or close is pending. */
    int morse_stop_pending;
    /* How long rig_close() lets the Morse thread hand queued text to the
     * radio before it tells a send to give up; see morse_data_handler_stop(). */
    int morse_close_drain_ms;
    /* How many times the thread that holds the rig lock has taken it:
     * rig_lock() is recursive.  Changed and read only by that thread. */
    int api_lock_depth;
    /* Selection fallbacks are denied during passive polling under api_mutex. */
    int passive_vfo_poll;
    /* Guards publication, admission, and destruction of STATE(rig)->fifo_morse.
     * Lock order: api_mutex (rig_lock) -> morse_fifo_mutex -> fifo->mutex. */
    pthread_mutex_t morse_fifo_mutex;
    int morse_fifo_accepting;
    int morse_closing;
    morse_checkpoint_fn morse_checkpoint;
    void *morse_checkpoint_arg;
};

static int morse_is_closing(const RIG *rig)
{
    return __atomic_load_n(&rig->private_addr->morse_closing, __ATOMIC_ACQUIRE);
}

void rig_set_morse_checkpoint(RIG *rig, morse_checkpoint_fn callback, void *arg)
{
    rig->private_addr->morse_checkpoint = callback;
    rig->private_addr->morse_checkpoint_arg = arg;
}

static void morse_checkpoint(RIG *rig, enum morse_checkpoint checkpoint)
{
    struct rig_private *priv = rig->private_addr;

    if (priv->morse_checkpoint)
    {
        priv->morse_checkpoint(checkpoint, priv->morse_checkpoint_arg);
    }
}

static void morse_stop_request(RIG *rig)
{
    __atomic_add_fetch(&rig->private_addr->morse_stop_seq, 1, __ATOMIC_RELEASE);
}

/* The stop count a send is issued under; see struct rig_private. */
static int morse_send_issued(const RIG *rig)
{
    return __atomic_load_n(&rig->private_addr->morse_stop_seq, __ATOMIC_ACQUIRE);
}

/*
 * Takes the rig lock for a send issued under stop count seq, once no
 * stop or close is pending.  A caller that already holds the rig lock
 * (rig_lock() is recursive) cannot let a pending stop have it, so then
 * returns -RIG_BUSBUSY without the lock: the caller can let go and retry.
 */
static int morse_send_lock(RIG *rig, int seq)
{
    struct rig_private *priv = rig->private_addr;

    rig_lock(rig, 1);

    while (__atomic_load_n(&priv->morse_stop_pending, __ATOMIC_ACQUIRE) > 0)
    {
        if (priv->api_lock_depth > 1)
        {
            rig_lock(rig, 0);
            rig_debug(RIG_DEBUG_WARN, "%s: a stop waits for the rig lock the "
                      "caller holds; not sending\n", __func__);
            return -RIG_BUSBUSY;
        }

        rig_lock(rig, 0);
        morse_checkpoint(rig, MORSE_SEND_WAITING_FOR_STOP);
        hl_usleep(10 * 1000);
        rig_lock(rig, 1);
    }

    if (!STATE(rig)->comm_state)
    {
        rig_lock(rig, 0);
        return -RIG_EINVAL;
    }

    __atomic_store_n(&priv->morse_send_seq, seq, __ATOMIC_RELAXED);
    return RIG_OK;
}

/*
 * Counts up a stop and empties the Morse queue in one step under the
 * queue's mutex, the one morse_take_queued() takes text under: text taken
 * before the stop carries the old count and is dropped, text queued after
 * it is taken with the new one.
 */
static void morse_stop_and_empty_queue(RIG *rig)
{
    struct rig_private *priv = rig->private_addr;
    FIFO_RIG *fifo;

    pthread_mutex_lock(&priv->morse_fifo_mutex);
    fifo = STATE(rig)->fifo_morse;

    if (fifo == NULL)
    {
        morse_stop_request(rig);
        pthread_mutex_unlock(&priv->morse_fifo_mutex);
        return;
    }

    pthread_mutex_lock(&fifo->mutex);
    morse_stop_request(rig);
    fifo->head = fifo->tail;
    pthread_mutex_unlock(&fifo->mutex);
    pthread_mutex_unlock(&priv->morse_fifo_mutex);
    rig_debug(RIG_DEBUG_TRACE, "%s: Morse queue emptied\n", __func__);
}

/*
 * Empties the Morse queue after a hard send failure of text taken under
 * stop count seq, unless a stop has come since: that stop already emptied
 * the queue, and what is queued now was issued after it.  Checked and
 * emptied in one step under the queue's mutex, as a stop does.
 */
static void morse_empty_queue_unless_stopped(RIG *rig, int seq)
{
    FIFO_RIG *fifo = STATE(rig)->fifo_morse;

    pthread_mutex_lock(&fifo->mutex);

    if (morse_send_issued(rig) == seq)
    {
        fifo->head = fifo->tail;
    }

    pthread_mutex_unlock(&fifo->mutex);
}

enum morse_queue_result
{
    MORSE_QUEUE_HANDLED,
    MORSE_QUEUE_CLOSING,
    MORSE_QUEUE_NONE,
};

/*
 * Queues text issued under stop count seq, in one step under the queue's
 * mutex, the one morse_stop_and_empty_queue() counts up a stop under: text
 * issued before a stop that has already emptied the queue is dropped, not
 * queued after it.  Serialized with FIFO publication and teardown under
 * morse_fifo_mutex so external callers cannot race close.
 */
static enum morse_queue_result morse_try_queue_issued(RIG *rig,
        const char *msg,
        int seq,
        int *retcode)
{
    struct rig_private *priv = rig->private_addr;
    FIFO_RIG *fifo;

    pthread_mutex_lock(&priv->morse_fifo_mutex);
    fifo = STATE(rig)->fifo_morse;

    if (priv->morse_fifo_accepting && fifo != NULL)
    {
        *retcode = RIG_OK;
        pthread_mutex_lock(&fifo->mutex);

        if (morse_send_issued(rig) == seq)
        {
            *retcode = hl_push_locked(fifo, msg);
        }
        else
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: text issued before a stop dropped\n",
                      __func__);
        }

        pthread_mutex_unlock(&fifo->mutex);
        pthread_mutex_unlock(&priv->morse_fifo_mutex);
        return MORSE_QUEUE_HANDLED;
    }

    if (morse_is_closing(rig))
    {
        pthread_mutex_unlock(&priv->morse_fifo_mutex);
        return MORSE_QUEUE_CLOSING;
    }

    pthread_mutex_unlock(&priv->morse_fifo_mutex);
    return MORSE_QUEUE_NONE;
}

/*
 * How many of the len characters still to send go in the next call, at
 * most chunk.  A text of one character means a stored message on several
 * rigs (newcat and the FTX-1 play keyer memory "1".."5", and refuse other
 * single characters), so a longer text never leaves one character for a
 * call of its own: with 50 a call, 51 characters go as 49 and 2.
 * Never returns 0 for a non-empty text, so callers always make progress.
 */
static int morse_next_chunk(int len, int chunk)
{
    if (len <= chunk)
    {
        return len;
    }

    // A rig that takes one character a call has no choice.
    return len - chunk == 1 && chunk > 1 ? chunk - 1 : chunk;
}

/*
 * Takes the next piece of the Morse queue, up to max characters, into buf
 * (NUL terminated), and the stop count it was taken under, in one step
 * under the queue's mutex.  The piece is cut as morse_next_chunk() cuts
 * direct text.  Returns the number of characters taken.
 */
static int morse_take_queued(RIG *rig, char *buf, int max, int *seq)
{
    FIFO_RIG *fifo = STATE(rig)->fifo_morse;
    int queued;
    int n;

    pthread_mutex_lock(&fifo->mutex);
    *seq = morse_send_issued(rig);
    queued = (fifo->tail - fifo->head + HAMLIB_FIFO_SIZE) % HAMLIB_FIFO_SIZE;
    max = morse_next_chunk(queued, max);

    for (n = 0; n < max && fifo->head != fifo->tail; n++)
    {
        buf[n] = fifo->data[fifo->head];
        fifo->head = (fifo->head + 1) % HAMLIB_FIFO_SIZE;
    }

    pthread_mutex_unlock(&fifo->mutex);
    buf[n] = '\0';
    return n;
}

/* Keep new sends out while the stop or close waits for the API lock. */
static void morse_stop_begin(RIG *rig)
{
    __atomic_add_fetch(&rig->private_addr->morse_stop_pending, 1,
                       __ATOMIC_ACQ_REL);
}

static void morse_stop_end(RIG *rig)
{
    __atomic_sub_fetch(&rig->private_addr->morse_stop_pending, 1,
                       __ATOMIC_ACQ_REL);
}

int rig_morse_abort_requested(RIG *rig)
{
    struct rig_private *priv = rig->private_addr;

    return __atomic_load_n(&priv->morse_stop_seq, __ATOMIC_ACQUIRE)
           != __atomic_load_n(&priv->morse_send_seq, __ATOMIC_RELAXED);
}

void rig_set_raw_hooks(RIG *rig, rig_raw_prepare_t prepare,
                       rig_raw_complete_t complete)
{
    rig->private_addr->raw_prepare = prepare;
    rig->private_addr->raw_complete = complete;
}

void rig_set_vfo_hooks(RIG *rig, rig_vfo_prepare_t prepare,
                       rig_vfo_finish_t finish, setting_t global_funcs)
{
    rig->private_addr->vfo_prepare = prepare;
    rig->private_addr->vfo_finish = finish;
    rig->private_addr->global_funcs = global_funcs;
}

int rig_func_is_global(RIG *rig, setting_t func)
{
    return rig->private_addr && (rig->private_addr->global_funcs & func);
}

int rig_vfo_is_current(RIG *rig, vfo_t vfo)
{
    /* A front-panel change can leave a remembered letter on either receiver. */
    return vfo == RIG_VFO_CURR || (!rig_has_independent_main_sub_vfos(rig)
                                   && vfo == rig_get_current_vfo_state(rig));
}

static int prepare_vfo(RIG *rig, vfo_t vfo, struct rig_vfo_scope *scope)
{
    if (rig->private_addr && rig->private_addr->vfo_prepare)
    {
        int ret;
        LOCK(1);
        ret = rig->private_addr->vfo_prepare(rig, vfo, scope);

        if (ret != RIG_OK) { LOCK(0); }

        return ret;
    }

    if (!rig->caps->set_vfo)
    {
        return -RIG_ENAVAIL;
    }

    scope->saved_vfo = rig_get_current_vfo_state(rig);
    HAMLIB_TRACE;
    return rig->caps->set_vfo(rig, vfo);
}

static int finish_vfo(RIG *rig, const struct rig_vfo_scope *scope, int result)
{
    if (rig->private_addr && rig->private_addr->vfo_finish)
    {
        int ret = rig->private_addr->vfo_finish(rig, scope, result);
        LOCK(0);
        return ret;
    }

    int restore = rig->caps->set_vfo(rig, scope->saved_vfo);
    return result == RIG_OK ? restore : result;
}

int rig_prepare_setting(RIG *rig, vfo_t vfo, struct rig_vfo_scope *scope)
{
    if (!rig->caps->set_vfo) { return -RIG_ENTARGET; }

    return prepare_vfo(rig, vfo, scope);
}

int rig_finish_setting(RIG *rig, const struct rig_vfo_scope *scope, int result)
{
    int ret = finish_vfo(rig, scope, result);
    /* Legacy settings and tone operations ignore restoration errors. */
    return rig->private_addr && rig->private_addr->vfo_finish ? ret : result;
}

void rig_set_independent_main_sub_vfos(RIG *rig)
{
    rig->private_addr->independent_main_sub_vfos = 1;
}

void rig_set_passive_status_hook(RIG *rig, rig_passive_status_t observe)
{
    rig->private_addr->passive_status = observe;
}

int rig_has_independent_main_sub_vfos(const RIG *rig)
{
    return rig->private_addr && rig->private_addr->independent_main_sub_vfos;
}

int rig_is_passive_vfo_poll(const RIG *rig)
{
    return rig->private_addr && rig->private_addr->passive_vfo_poll;
}

static void no_get_vfo_set(RIG *rig)
{
    // Set under the API mutex but read outside it; it publishes no other state.
    __atomic_store_n(&rig->private_addr->no_get_vfo, 1, __ATOMIC_RELAXED);
}

int HAMLIB_API rig_has_get_vfo(RIG *rig)
{
    return rig->caps->get_vfo != NULL
           && !__atomic_load_n(&rig->private_addr->no_get_vfo, __ATOMIC_RELAXED);
}

/*
 * Data structure to track the opened rig (by rig_open)
 */
struct opened_rig_l
{
    RIG *rig;
    struct opened_rig_l *next;
};
static struct opened_rig_l *opened_rig_list = { NULL };
//! @endcond


/* My intention was to add this to the internal documentation, but Daxygen
 * up through version 1.14 resolutely refuses to include it without doing
 * project-wide settings like ENABLE_STATIC=yes and HIDE_UNDOC_MEMBERS=yes.
 *
 * Perhaps one day.  Sigh...
 */
//! @cond hl_static
/**
 * @brief Plain text descriptions of Hamlib error codes.
 *
 * @ingroup lib_internal
 *
 * @note Careful, the order must be the same as their RIG_E* counterpart in
 * rig_errcode_e and this structure must be kept in sync with rig_errcode_e!
 *
 * @todo Localise the messages.
 */
static const char *const rigerror_table[] =
{
    "Command completed successfully",
    "Invalid parameter",
    "Invalid configuration",
    "Memory shortage",
    "Feature not implemented",
    "Communication timed out",
    "IO error",
    "Internal Hamlib error",
    "Protocol error",
    "Command rejected by the rig",
    "Command performed, but arg truncated, result not guaranteed",
    "Feature not available",
    "Target VFO unaccessible",
    "Communication bus error",
    "Communication bus collision",
    "NULL RIG handle or invalid pointer parameter",
    "Invalid VFO",
    "Argument out of domain of func",
    "Function deprecated",
    "Security error password not provided or crypto failure",
    "Rig is not powered on",
    "Limit exceeded",
    "Access denied"
};
//! @endcond

/**
 * @brief Convenience macro calculating `rigerror_table` size.
 *
 * @ingroup lib_internal
 *
 * Used to ensure access beyond the end of `rigerror_table` does
 * not occur.
 * */
#define ERROR_TBL_SZ (sizeof(rigerror_table)/sizeof(char *))

//! @cond Doxygen_Suppress
typedef struct async_data_handler_args_s
{
    RIG *rig;
} async_data_handler_args;

typedef struct async_data_handler_priv_data_s
{
    pthread_t thread_id;
    async_data_handler_args args;
    pthread_t reader;   /* set by the thread itself, under async_reader_lock */
    int reader_known;
} async_data_handler_priv_data;

static int start_pthread(pthread_t *thread, void *(*routine)(void *), void *arg);
static int async_data_handler_stop(RIG *rig);
static void *async_data_handler(void *arg);

/* The reader stores its own thread ID: pthread_create() can store thread_id
 * after the thread has started (macOS does).  No thread-local variable or
 * pthread key, as making one can fail or abort (emulated TLS). */
static pthread_mutex_t async_reader_lock = PTHREAD_MUTEX_INITIALIZER;

/* Whether the caller is the rig's own async reader, which runs the
 * application's callbacks.  rig_open(), rig_close() and rig_cleanup()
 * refuse it: stopping the reader from the reader would cancel the caller. */
static int called_by_own_reader(const RIG *rig)
{
    const async_data_handler_priv_data *priv;
    int own;

    if (rig == NULL || STATE(rig) == NULL)
    {
        return 0;
    }

    priv = (const async_data_handler_priv_data *)
           STATE(rig)->async_data_handler_priv_data;

    if (priv == NULL)
    {
        return 0;
    }

    pthread_mutex_lock(&async_reader_lock);
    own = priv->reader_known && pthread_equal(pthread_self(), priv->reader);
    pthread_mutex_unlock(&async_reader_lock);

    return own;
}

typedef struct morse_data_handler_args_s
{
    RIG *rig;
} morse_data_handler_args;

typedef struct morse_data_handler_priv_data_s
{
    pthread_t thread_id;
    morse_data_handler_args args;
    int keyspd;
    int give_up;    /* close has stopped waiting for the queue to drain */
    int exited;     /* the thread is leaving */
} morse_data_handler_priv_data;

/* The default for rig_private.morse_close_drain_ms.  An explicit
 * rig_stop_morse() does not wait. */
#define MORSE_CLOSE_DRAIN_MS 10000

static int morse_data_handler_stop(RIG *rig);
int morse_data_handler_set_keyspd(RIG *rig, int keyspd);
static void *morse_data_handler(void *arg);

/*
 * track which rig is opened (with rig_open)
 * needed at least for transceive mode
 */
static int add_opened_rig(RIG *rig)
{
    struct opened_rig_l *p;

    ENTERFUNC2;
    p = (struct opened_rig_l *)calloc(1, sizeof(struct opened_rig_l));

    if (!p)
    {
        RETURNFUNC2(-RIG_ENOMEM);
    }

    p->rig = rig;
    p->next = opened_rig_list;
    opened_rig_list = p;

    RETURNFUNC2(RIG_OK);
}


static int remove_opened_rig(const RIG *rig)
{
    struct opened_rig_l *p, *q;
    q = NULL;

    for (p = opened_rig_list; p; p = p->next)
    {
        if (p->rig == rig)
        {
            if (q == NULL)
            {
                opened_rig_list = opened_rig_list->next;
            }
            else
            {
                q->next = p->next;
            }

            free(p);
            return (RIG_OK);
        }

        q = p;
    }

    return (-RIG_EINVAL); /* Not found in list ! */
}
//! @endcond


/**
 * \brief execs cfunc() on each opened rig
 * \param cfunc The function to be executed on each rig
 * \param data  Data pointer to be passed to cfunc()
 *
 *  Calls cfunc() function for each opened rig.
 *  The contents of the opened rig table
 *  is processed in random order according to a function
 *  pointed to by \a cfunc, which is called with two arguments,
 *  the first pointing to the RIG handle, the second
 *  to a data pointer \a data.
 *  If \a data is not needed, then it can be set to NULL.
 *  The processing of the opened rig table is stopped
 *  when cfunc() returns 0.
 * \internal
 *
 * \return always RIG_OK.
 */
// cppcheck-suppress unusedFunction
int foreach_opened_rig(int (*cfunc)(RIG *, rig_ptr_t), rig_ptr_t data)
{
    struct opened_rig_l *p;

    for (p = opened_rig_list; p; p = p->next)
    {
        if ((*cfunc)(p->rig, data) == 0)
        {
            return (RIG_OK);
        }
    }

    return (RIG_OK);
}


char debugmsgsave[DEBUGMSGSAVE_SIZE] = "";
char debugmsgsave2[DEBUGMSGSAVE_SIZE] = ""; // deprecated
char debugmsgsave3[DEBUGMSGSAVE_SIZE] = ""; // deprecated

MUTEX(mutex_debugmsgsave);


/**
 * @brief Handle stack trace messages.
 * 
 * @ingroup lib_internal
 *
 * Maintains an array of debug messages to build a stack trace of up to 20
 * lines.
 *
 * @sa rigerror()
 */
void add2debugmsgsave(const char *s)
{
    const size_t maxmsg = DEBUGMSGSAVE_SIZE / 2;
    size_t append_len;
    size_t current_len;
    size_t i;
    size_t nlines;
    char *keep;

    MUTEX_LOCK(mutex_debugmsgsave);

    current_len = strlen(debugmsgsave);
    keep = debugmsgsave;

    for (i = 0, nlines = 0; i < current_len; ++i)
    {
        if (debugmsgsave[i] == '\n') { ++nlines; }
    }

    while (nlines > 19 || current_len > maxmsg)
    {
        char *newline = strchr(keep, '\n');

        if (newline == NULL)
        {
            keep += current_len;
            current_len = 0;
            break;
        }

        size_t remove_len = (size_t)(newline + 1 - keep);
        keep = newline + 1;
        current_len -= remove_len;
        --nlines;
    }

    if (keep != debugmsgsave)
    {
        memmove(debugmsgsave, keep, current_len + 1);
    }

    append_len = strlen(s);
    if (append_len <= sizeof(debugmsgsave) - current_len - 1)
    {
        memmove(debugmsgsave + current_len, s, append_len + 1);
    }

    MUTEX_UNLOCK(mutex_debugmsgsave);
}


/**
 * \brief Get the string describing the passed error code.
 *
 * Simple version of rigerror() as it only outputs a short predefined string.
 *
 * \param errnum The error code defined in #rig_errcode_e, e.g. RIG_OK.
 *
 * \return The matched description string from `rigerror_table`, otherwise
 * `"ERR_OUT_OF_RANGE"` if `errnum` exceeds the number of strings defined in
 * `rigerror_table`.
 *
 * \todo Support gettext/localization
 */
const char *HAMLIB_API rigerror2(int errnum) // returns single-line message
{
    errnum = abs(errnum);

    if (errnum >= ERROR_TBL_SZ)
    {
        // This should not happen, but if it happens don't return NULL
        return "ERR_OUT_OF_RANGE";
    }

    static char msg[DEBUGMSGSAVE_SIZE / 2];
    snprintf(msg, sizeof(msg), "%s\n", rigerror_table[errnum]);
    return msg;
}


/**
 * @brief Add error message to debug output.
 *
 * \param errnum The error code defined in #rig_errcode_e, e.g. RIG_OK.
 *
 * @return Pointer to the complete debug output otherwise `"ERR_OUT_OF_RANGE"`
 * if `errnum` exceeds the number of strings defined in `rigerror_table`.
 *
 * @sa add2debugmsgsave()
 *
 * \todo Support gettext/localization
 */
const char *HAMLIB_API rigerror(int errnum)
{
    errnum = abs(errnum);

    if (errnum >= ERROR_TBL_SZ)
    {
        // This should not happen, but if it happens don't return NULL
        return "ERR_OUT_OF_RANGE";
    }

    static char msg[DEBUGMSGSAVE_SIZE];
#if 0
    // we have to remove LF from debugmsgsave since calling function controls LF
    char *p = &debugmsgsave[strlen(debugmsgsave) - 1];

    if (*p == '\n') { *p = 0; }

#endif

#if 0
    SNPRINTF(msg, sizeof(msg), "%.80s\n%.15000s%.15000s%.15000s",
             rigerror_table[errnum],
             debugmsgsave3, debugmsgsave2, debugmsgsave);
#else
    snprintf(msg, sizeof(msg), "%s\n", rigerror_table[errnum]);
    add2debugmsgsave(msg);
    snprintf(msg, sizeof(msg), "%s", debugmsgsave);
#endif
    return msg;
}

// We use a couple of defined pointer to determine if the shared library changes
void *caps_test_rig_model = &caps_test.rig_model;
void *caps_test_macro_name = &caps_test.macro_name;

// check and show WARN if rig_caps structure doesn't match
// this tests for shared library incompatibility
static int rig_check_rig_caps()
{
    int rc = RIG_OK;

    if (&caps_test.rig_model != caps_test_rig_model)
    {
        rc = -RIG_EINTERNAL;
        rig_debug(RIG_DEBUG_WARN, "%s: shared library change#1\n", __func__);
    }

    if (&caps_test.macro_name != caps_test_macro_name)
    {
        rc = -RIG_EINTERNAL;
        rig_debug(RIG_DEBUG_WARN, "%s: shared library change#2\n", __func__);
    }

    //if (rc != RIG_OK)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: p1=%p, p2=%p, rig_model=%p, macro_name=%p\n",
                  __func__, caps_test_rig_model, caps_test_macro_name, &caps_test.rig_model,
                  &caps_test.macro_name);
    }

    return (rc);
}

/* Final cleanup of rig structure
 *
 * Release all allocations for this rig, including the rig_struct
 * Clear them to catch use-after-free errors
 */
static void vaporize(RIG *rig)
{
    if (rig->cache_addr)
    {
        rig_cache_destroy(rig->cache_addr);
        rig->cache_addr = NULL;
    }

    if (RIGPORT(rig))
    {
        free(RIGPORT(rig));
        RIGPORT(rig) = NULL;
    }

    if (PTTPORT(rig))
    {
        free(PTTPORT(rig));
        PTTPORT(rig) = NULL;
    }

    if (DCDPORT(rig))
    {
        free(DCDPORT(rig));
        DCDPORT(rig) = NULL;
    }

    if (STATE(rig))
    {
        if (STATE(rig)->fifo_morse)
        {
            destroyFIFO(STATE(rig)->fifo_morse);
            free(STATE(rig)->fifo_morse);
            STATE(rig)->fifo_morse = NULL;
        }

        free(STATE(rig));
        STATE(rig) = NULL;
    }

    if (rig->private_addr)
    {
        pthread_mutex_destroy(&rig->private_addr->morse_fifo_mutex);
        free(rig->private_addr);
        rig->private_addr = NULL;
    }

    /* Other buffers go here, as they are converted
     *  to pointers/calloc - WIP
     */

    free(rig);
    return;
}

/**
 * \brief Allocate a new #RIG handle.
 * \param rig_model The rig model for this new handle
 *
 * Allocates a new RIG handle and initializes the associated data
 * for \a rig_model.
 *
 * \return a pointer to the #RIG handle otherwise NULL if memory allocation
 * failed or \a rig_model is unknown (e.g. backend autoload failed).
 *
 * \sa rig_cleanup(), rig_open()
 */
RIG *HAMLIB_API rig_init(rig_model_t rig_model)
{
    RIG *rig;
    const struct rig_caps *caps;
    struct rig_state *rs;
    hamlib_port_t *rp, *pttp, *dcdp;
    int i;
    size_t needed;

    if (rig_test_2038(NULL))
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: 2038 time test failed....some time values may be incorrect\n", __func__);
    }
    else
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: 2038 time test passed\n", __func__);
    }

    rig_check_rig_caps();

    rig_check_backend(rig_model);

    caps = rig_get_caps(rig_model);

    if (!caps)
    {
        return (NULL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: rig_model=%s %s %s\n", __func__,
              caps->mfg_name,
              caps->model_name, caps->version);

    if (caps->hamlib_check_rig_caps != NULL)
    {
        if (caps->hamlib_check_rig_caps[0] != 'H'
                || strncmp(caps->hamlib_check_rig_caps, HAMLIB_CHECK_RIG_CAPS,
                           strlen(caps->hamlib_check_rig_caps)) != 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: Error validating integrity of rig_caps\nPossible hamlib DLL incompatibility\n",
                      __func__);
            return (NULL);
        }
    }
    else
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: backend for %s does not contain hamlib_check_rig_caps\n", __func__,
                  caps->model_name);
    }

    /*
     * okay, we've found it. Allocate some memory and set it to zeros,
     * and especially  the callbacks
     */
    needed = sizeof(RIG);
    rig_debug(RIG_DEBUG_TRACE, "Requesting %zu bytes for rig_struct\n", needed);
    rig = calloc(1, needed);

    if (rig == NULL)
    {
        /*
         * FIXME: how can the caller know it's a memory shortage,
         *        and not "rig not found" ?
         */
        return (NULL);
    }

    /* caps is const, so we need to tell compiler
       that we know what we are doing */
    rig->caps = (struct rig_caps *) caps;

    /*
     * populate the rig->state
     * TODO: read the Preferences here!
     */
    // Allocate and link rig_state
    needed = sizeof(struct rig_state);
    rig_debug(RIG_DEBUG_TRACE, "Requesting %zu bytes for rig_state\n", needed);
    rs = STATE(rig) = calloc(1, needed);
    if (!rs) {
        rig_debug(RIG_DEBUG_ERR, "%s: State allocation failed\n", __func__);
        vaporize(rig);
        return NULL;
    }

    pthread_mutex_init(&rs->mutex_set_transaction, NULL);

    // Allocate and link ports
    needed = sizeof(hamlib_port_t);
    rig_debug(RIG_DEBUG_TRACE, "Requesting %zu bytes for each port\n", needed);
    //TODO: Do we always need all three?
    rp = RIGPORT(rig) = calloc(1, needed);
    pttp = PTTPORT(rig) = calloc(1, needed);
    dcdp = DCDPORT(rig) = calloc(1, needed);
    if (!rp || !pttp || !dcdp)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Port calloc failed\n", __func__);
        vaporize(rig);
        return NULL;
    }

    rig->cache_addr = rig_cache_create();

    if (!rig->cache_addr)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Cache allocation failed\n", __func__);
        vaporize(rig);
        return NULL;
    }

    rig->private_addr = calloc(1, sizeof(struct rig_private));

    if (!rig->private_addr)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Private data allocation failed\n", __func__);
        vaporize(rig);
        return NULL;
    }

    pthread_mutex_init(&rig->private_addr->morse_fifo_mutex, NULL);
    rig->private_addr->morse_close_drain_ms = MORSE_CLOSE_DRAIN_MS;
    rs->rig_model = caps->rig_model;
    rs->priv = NULL;
    rs->async_data_enabled = 0;
    //    rs->depth = 1;
    rs->comm_state = 0;
    rig_comm_status_store(rs, RIG_COMM_STATUS_DISCONNECTED);
    rs->tuner_control_pathname = DEFAULT_TUNER_CONTROL_PATHNAME;
    rs->stream_source_id = -1;
    strncpy(rs->client_version, "Hamlib", sizeof(rs->client_version));

    rp->fd = -1;
    pttp->fd = -1;
#if 0 // extra debug if needed
    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): %p rs->comm_state==0?=%d\n", __func__,
              __LINE__, &rs->comm_state,
              rs->comm_state);
#endif
    rp->type.rig = caps->port_type; /* default from caps */
    rp->asyncio = 0;

    switch (caps->port_type)
    {
    case RIG_PORT_SERIAL:
        strncpy(rp->pathname, DEFAULT_SERIAL_PORT, HAMLIB_FILPATHLEN - 1);
        rp->parm.serial.rate = caps->serial_rate_max;   /* fastest ! */
        rp->parm.serial.data_bits = caps->serial_data_bits;
        rp->parm.serial.stop_bits = caps->serial_stop_bits;
        rp->parm.serial.parity = caps->serial_parity;
        rp->parm.serial.handshake = caps->serial_handshake;
        break;

    case RIG_PORT_PARALLEL:
        strncpy(rp->pathname, DEFAULT_PARALLEL_PORT, HAMLIB_FILPATHLEN - 1);
        break;

    /* Adding support for CM108 GPIO.  This is compatible with CM108 series
     * USB audio chips from CMedia and SSS1623 series USB audio chips from 3S
     */
    case RIG_PORT_CM108:
        strncpy(rp->pathname, DEFAULT_CM108_PORT, HAMLIB_FILPATHLEN);

        if (rp->parm.cm108.ptt_bitnum == 0)
        {
            rp->parm.cm108.ptt_bitnum = DEFAULT_CM108_PTT_BITNUM;
            pttp->parm.cm108.ptt_bitnum = DEFAULT_CM108_PTT_BITNUM;
        }

        break;

    case RIG_PORT_GPIO:
        strncpy(rp->pathname, DEFAULT_GPIO_PORT, HAMLIB_FILPATHLEN);
        break;

    case RIG_PORT_NETWORK:
    case RIG_PORT_UDP_NETWORK:
        strncpy(rp->pathname, "127.0.0.1:4532", HAMLIB_FILPATHLEN - 1);
        break;

    default:
        strncpy(rp->pathname, "", HAMLIB_FILPATHLEN - 1);
    }

    rp->write_delay = caps->write_delay;
    rp->post_write_delay = caps->post_write_delay;
    rp->timeout = caps->timeout;

    // since we do two timeouts now we can cut the timeout in half for serial
    if (caps->port_type == RIG_PORT_SERIAL && caps->timeout_retry >= 0)
    {
        rp->timeout /= 2;
    }

    rp->retry = caps->retry;

    if (caps->timeout_retry < 0)
    {
        // Rigs may disable read timeout retries
        rp->timeout_retry = 0;
    }
    else if (caps->timeout_retry == 0)
    {
        // Default to 1 retry for read timeouts
        rp->timeout_retry = 1;
    }
    else
    {
        rp->timeout_retry = caps->timeout_retry;
    }

    pttp->type.ptt = caps->ptt_type;
    dcdp->type.dcd = caps->dcd_type;

    rs->vfo_comp = 0.0; /* override it with preferences */
    rs->vfo_ops = caps->vfo_ops;
    rig_set_rx_vfo_state(rig, RIG_VFO_CURR);  /* we don't know yet! */
    rig_set_vfo_state(rig, RIG_VFO_CURR, RIG_VFO_CURR);
    rig_set_poll_interval(rig, 1000); // enable polling by default
#if 0
    rs->multicast_data_addr =
        "224.0.0.1"; // do not enable multicast data publishing by default
    rs->multicast_cmd_addr =
        "224.0.0.2"; // enable multicast command server by default
#else
    rs->multicast_data_addr =
        "0.0.0.0"; // do not enable multicast data publishing by default
    rs->multicast_cmd_addr =
        "0.0.0.0"; // enable multicast command server by default
#endif
    rs->multicast_data_port = 4532;
    rs->multicast_cmd_port = 4532;
    rs->lo_freq = 0;
    rs->targetable_vfo = rig->caps->targetable_vfo;
    rs->model_name = rig->caps->model_name;
    rs->mfg_name = rig->caps->mfg_name;
    rs->version = rig->caps->version;
    rs->copyright = rig->caps->copyright;
    rs->status = rig->caps->status;

    // We are using range_list1 as the default
    // Eventually we will have separate model number for different rig variations
    // So range_list1 will become just range_list (per model)
    // See ic9700.c for a 5-model example
    // Every rig should have a rx_range
    // Rig backends need updating for new range_list format
    memcpy(rs->rx_range_list, caps->rx_range_list1,
           sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
    memcpy(rs->tx_range_list, caps->tx_range_list1,
           sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);

    // if we don't have list1 we'll try list2
    if (rs->rx_range_list[0].startf == 0)
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s: rx_range_list1 is empty, using rx_range_list2\n", __func__);
        memcpy(rs->tx_range_list, caps->rx_range_list2,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
        memcpy(rs->rx_range_list, caps->tx_range_list2,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
    }

    if (rs->tx_range_list[0].startf == 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: rig does not have tx_range!!\n", __func__);
        //return(NULL); // this is not fatal
    }

    //if (rs->level_gran)
    {
        memcpy(rs->level_gran, rig->caps->level_gran, sizeof(rs->level_gran));
    }

    /* A backend that learns its tones when it opens (netrigctl, quisk)
     * points these at its own storage; the caps are shared between rigs. */
    rs->ctcss_list = rig->caps->ctcss_list;
    rs->dcs_list = rig->caps->dcs_list;

#if 0 // this is no longer applicable -- replace it with something?

// we need to be able to figure out what model radio we have
// before we can set up the rig_state with the rig's specific freq range
// if we can't figure out what model rig we have this is impossible
// so we will likely have to make this a parameter the user provides
// or eliminate this logic entirely and make specific RIG_MODEL entries
    switch (rs->itu_region)
    {
    case RIG_ITU_REGION1:
        memcpy(rs->tx_range_list, caps->tx_range_list1,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
        memcpy(rs->rx_range_list, caps->rx_range_list1,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
        break;

    case RIG_ITU_REGION2:
    case RIG_ITU_REGION3:
    default:
        memcpy(rs->tx_range_list, caps->tx_range_list2,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
        memcpy(rs->rx_range_list, caps->rx_range_list2,
               sizeof(struct freq_range_list)*HAMLIB_FRQRANGESIZ);
        break;
    }

#endif
    rs->vfo_list = 0;
    rs->mode_list = 0;

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(caps->rx_range_list1[i]); i++)
    {
        rs->vfo_list |= caps->rx_range_list1[i].vfo;
        rs->mode_list |= caps->rx_range_list1[i].modes;
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(caps->tx_range_list1[i]); i++)
    {
        rs->vfo_list |= caps->tx_range_list1[i].vfo;
        rs->mode_list |= caps->tx_range_list1[i].modes;
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(caps->rx_range_list2[i]); i++)
    {
        rs->vfo_list |= caps->rx_range_list2[i].vfo;
        rs->mode_list |= caps->rx_range_list2[i].modes;
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(caps->tx_range_list2[i]); i++)
    {
        rs->vfo_list |= caps->tx_range_list2[i].vfo;
        rs->mode_list |= caps->tx_range_list2[i].modes;
    }

    if (rs->vfo_list & RIG_VFO_A) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_A\n", __func__); }

    if (rs->vfo_list & RIG_VFO_B) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_B\n", __func__); }

    if (rs->vfo_list & RIG_VFO_C) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_C\n", __func__); }

    if (rs->vfo_list & RIG_VFO_SUB_A) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_SUB_A\n", __func__); }

    if (rs->vfo_list & RIG_VFO_SUB_B) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_SUB_B\n", __func__); }

    if (rs->vfo_list & RIG_VFO_MAIN_A) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_MAIN_A\n", __func__); }

    if (rs->vfo_list & RIG_VFO_MAIN_B) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_MAIN_B\n", __func__); }

    if (rs->vfo_list & RIG_VFO_SUB) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_SUB\n", __func__); }

    if (rs->vfo_list & RIG_VFO_MAIN) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_MAIN\n", __func__); }

    if (rs->vfo_list & RIG_VFO_MEM) { rig_debug(RIG_DEBUG_VERBOSE, "%s: rig has VFO_MEM\n", __func__); }

    memcpy(rs->preamp, caps->preamp, sizeof(int)*HAMLIB_MAXDBLSTSIZ);
    memcpy(rs->attenuator, caps->attenuator, sizeof(int)*HAMLIB_MAXDBLSTSIZ);
    memcpy(rs->tuning_steps, caps->tuning_steps,
           sizeof(struct tuning_step_list)*HAMLIB_TSLSTSIZ);
    memcpy(rs->filters, caps->filters,
           sizeof(struct filter_list)*HAMLIB_FLTLSTSIZ);
    memcpy(&rs->str_cal, &caps->str_cal,
           sizeof(cal_table_t));

    memcpy(rs->chan_list, caps->chan_list, sizeof(chan_t)*HAMLIB_CHANLSTSIZ);

    rs->has_get_func = caps->has_get_func;
    rs->has_set_func = caps->has_set_func;
    rs->has_get_level = caps->has_get_level;
    rs->has_set_level = caps->has_set_level;
    rs->has_get_parm = caps->has_get_parm;
    rs->has_set_parm = caps->has_set_parm;

    /* emulation by frontend */
    if ((caps->has_get_level & RIG_LEVEL_STRENGTH) == 0
            && (caps->has_get_level & RIG_LEVEL_RAWSTR) == RIG_LEVEL_RAWSTR
            && caps->str_cal.size)
    {
        rs->has_get_level |= RIG_LEVEL_STRENGTH;
    }

    memcpy(rs->level_gran, caps->level_gran, sizeof(gran_t)*RIG_SETTING_MAX);
    memcpy(rs->parm_gran, caps->parm_gran, sizeof(gran_t)*RIG_SETTING_MAX);

    rs->max_rit = caps->max_rit;
    rs->max_xit = caps->max_xit;
    rs->max_ifshift = caps->max_ifshift;
    rs->announces = caps->announces;

    rp->fd = pttp->fd = dcdp->fd = -1;
    // some rigs (like SDR) behave different when checking for power on
    // So we assume power is on until one of the backends KNOWS it is off
    rs->powerstat = RIG_POWER_ON; // default to power on until proven otherwise

    // Set up lock for any API entry point
    pthread_mutexattr_t api_attr;
    pthread_mutexattr_init(&api_attr);
    pthread_mutexattr_settype(&api_attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&rs->api_mutex, &api_attr);
    pthread_mutexattr_destroy(&api_attr);

    /*
     * Give the backend a chance to setup his private data
     * This must be done only once defaults are setup,
     * so the backend init can override rig_state.
     */
    if (caps->rig_init != NULL)
    {
        int retcode = caps->rig_init(rig);

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: backend_init failed!\n",
                      __func__);
            /* cleanup and exit */
            vaporize(rig);
            return (NULL);
        }
    }

    return (rig);
}


/*
 * Closes the PTT, DCD and rig ports, in that order; a PTT or DCD port
 * that shares the rig port's descriptor is left to the rig port, and one
 * whose open failed (fd still -1 or an error code) is not touched.  The
 * tail of rig_close(), also used when rig_open() fails after opening them.
 */
static void rig_close_ports(RIG *rig)
{
    hamlib_port_t *rp = RIGPORT(rig);
    hamlib_port_t *pttp = PTTPORT(rig);
    hamlib_port_t *dcdp = DCDPORT(rig);

    /*
     * FIXME: what happens if PTT and rig ports are the same?
     *          (eg. ptt_type = RIG_PTT_SERIAL)
     *
     * A PTT or DCD serial port of its own is closed with ser_close(), not
     * port_close(): only the rig port goes through port_open(), which sets
     * the async pipe descriptors to -1, so port_close() on the others would
     * take their zeroed descriptors for open pipes and close stdin.
     */
    switch (pttp->type.ptt)
    {
    case RIG_PTT_NONE:
    case RIG_PTT_RIG:
    case RIG_PTT_RIG_MICDATA:
        break;

    case RIG_PTT_SERIAL_RTS:

        // If port is already closed, do nothing
        if (pttp->fd > -1)
        {
            ser_set_rts(pttp, 0);

            if (pttp->fd != rp->fd)
            {
                ser_close(pttp);
            }
        }

        break;

    case RIG_PTT_SERIAL_DTR:

        // If port is already closed, do nothing
        if (pttp->fd > -1)
        {
            ser_set_dtr(pttp, 0);

            if (pttp->fd != rp->fd)
            {
                ser_close(pttp);
            }
        }

        break;

    case RIG_PTT_PARALLEL:
        if (pttp->fd > -1)
        {
            par_ptt_set(pttp, RIG_PTT_OFF);
            par_close(pttp);
        }

        break;

    case RIG_PTT_CM108:
        if (pttp->fd > -1)
        {
            cm108_ptt_set(pttp, RIG_PTT_OFF);
            cm108_close(pttp);
        }

        break;

    case RIG_PTT_GPIO:
    case RIG_PTT_GPION:
        if (pttp->fd > -1)
        {
            gpio_ptt_set(pttp, RIG_PTT_OFF);
            gpio_close(pttp);
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unsupported PTT type %d\n",
                  __func__,
                  pttp->type.ptt);
    }

    switch (dcdp->type.dcd)
    {
    case RIG_DCD_NONE:
    case RIG_DCD_RIG:
        break;

    case RIG_DCD_SERIAL_DSR:
    case RIG_DCD_SERIAL_CTS:
    case RIG_DCD_SERIAL_CAR:
        if (dcdp->fd > -1 && dcdp->fd != rp->fd)
        {
            ser_close(dcdp);
        }

        break;

    case RIG_DCD_PARALLEL:
        if (dcdp->fd > -1)
        {
            par_close(dcdp);
        }

        break;

    case RIG_DCD_GPIO:
    case RIG_DCD_GPION:
        if (dcdp->fd > -1)
        {
            gpio_close(dcdp);
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unsupported DCD type %d\n",
                  __func__,
                  dcdp->type.dcd);
    }

    dcdp->fd = pttp->fd = -1;

    port_close(rp, rp->type.rig);
}

/* Report the rig's power state during open and clear auto_power_on when it is
 * already on. Split out of rig_open() because the probe has to run at
 * different points depending on who owns the transport: for an ordinary port
 * the core has already opened it, but a RIG_PORT_CUSTOM backend only opens its
 * own transport inside caps->rig_open(), so probing before that would talk to
 * a closed port. */
static void rig_open_check_powerstat(RIG *rig, int skip_init)
{
    struct rig_state *rs = STATE(rig);
    powerstat_t powerflag;
    int status;

    if (rig->caps->get_powerstat == NULL || skip_init)
    {
        return;
    }

    status = rig_get_powerstat(rig, &powerflag);

    if (status == RIG_OK && (powerflag == RIG_POWER_OFF
                             || powerflag == RIG_POWER_STANDBY)
            && rs->auto_power_on == 0)
    {
        // rig_open() should succeed even if the rig is powered off, so simply log power status
        rig_debug(RIG_DEBUG_ERR,
                  "%s: rig power is off, use --set-conf=auto_power_on=1 or set_powerstat if power on is wanted\n",
                  __func__);
    }

    // don't need auto_power_on if power is already on
    if (status == RIG_OK && powerflag == RIG_POWER_ON) { rs->auto_power_on = 0; }

    if (status == -RIG_ETIMEOUT)
    {
        // rig_open() should succeed even if get_powerstat() fails,
        // as many rigs cannot get power status while powered off
        rig_debug(RIG_DEBUG_ERR, "%s: Some rigs cannot get_powerstat while off\n",
                  __func__);
        rig_debug(RIG_DEBUG_ERR, "%s: Known rigs: K3, K3S\n", __func__);
    }
}

/*
 * Undo an open that failed after the ports came up, so the caller may
 * retry rig_open() on the same handle.  Everything acquired so far goes
 * through the normal teardown: once the backend has opened, that is
 * rig_close() itself, which also stops any handler thread that did start
 * and drops the backend's stream state.  The CAT retry count rig_open()
 * lowers for the backend's initialization is restored.
 */
static void rig_open_unwind(RIG *rig, int status, int retry_save,
                            int backend_opened)
{
    struct rig_state *rs = STATE(rig);

    rig_debug(RIG_DEBUG_ERR, "%s: open failed after the ports were opened: %s\n",
              __func__, rigerror2(status));

    RIGPORT(rig)->retry = retry_save;

    if (backend_opened)
    {
        rig_close(rig);
    }
    else
    {
        if (rs->stream_state)
        {
            rig_stream_state_cleanup(rs->stream_state);
            rs->stream_state = NULL;
        }

        rig_close_ports(rig);
        __atomic_store_n(&rs->comm_state, 0, __ATOMIC_RELEASE);
    }

    rig_comm_status_store(rs, RIG_COMM_STATUS_ERROR);
}

/*
 * rig_open(), starting the handler threads with thread_start: a test can
 * make a late startup step fail with a starter that refuses.
 */
int rig_open_with_thread_start(RIG *rig, hamlib_thread_start_t thread_start)
{
    struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    struct rig_state *rs;
    hamlib_port_t *rp, *pttp, *dcdp;
    int status = RIG_OK;
    value_t parm_value;
    vfo_t current_vfo;
    //unsigned int net1, net2, net3, net4, net5, net6, net7, net8, port;
    int is_network = 0;
    int retval = 0;

    /* Before any logging: the application's debug callback runs under the
     * debug lock and can call this from the reader too */
    if (!rig || !rig->caps || called_by_own_reader(rig))
    {
        return -RIG_EINVAL;
    }

    rs = STATE(rig);

    if (rs->comm_state)
    {
        int auto_power_off = rs->auto_power_off;

        rs->auto_power_off = 0;
        rig_close(rig);
        rs->auto_power_off = auto_power_off;
        return -RIG_EINVAL;
    }

    ENTERFUNC2;

    caps = rig->caps;
    rp = RIGPORT(rig);
    const int backend_negotiates = caps->rig_model == RIG_MODEL_K4NET;
    pttp = PTTPORT(rig);
    dcdp = DCDPORT(rig);

    rp->rig = rig;

    if (strcmp(rp->pathname, "USB") == 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: 'USB' is not a valid COM port name\n", __func__);
        errno = 2;
        RETURNFUNC2(-RIG_EINVAL);
    }

    rig_settings_load_all(NULL); // load default .hamlib_settings
    // Read in our settings
    char *cwd = calloc(1, 4096);

    if (getcwd(cwd, 4096) == NULL)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: getcwd: %s\n", __func__, strerror(errno));
    }
    else
    {
        //rig_debug(RIG_DEBUG_VERBOSE, "%s: cwd=%s\n", __func__, cwd);
        const size_t path_size = 8192;
        char *path = calloc(1, path_size);
        extern char settings_file[4096];
        const char *xdgpath = getenv("XDG_CONFIG_HOME");

        strcpy(settings_file, "hamlib_settings");

        int len = -1;

        if (path == NULL)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: out of memory for settings path\n", __func__);
        }
        else if (xdgpath)
        {
            len = snprintf(path, path_size, "%s/%s/%s", xdgpath, cwd, settings_file);
        }
        else
        {
            len = snprintf(path, path_size, "%s/%s", cwd, settings_file);
        }

        if (len < 0 || (size_t) len >= path_size)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: no usable settings path\n", __func__);
        }
        else
        {
            FILE *fp = fopen(path, "r");

            if (fp != NULL)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: reading settings from %s\n", __func__,
                          path);
                fclose(fp);
            }
        }

        free(path);
    }

    free(cwd);

    // Enable async data only if it's enabled through conf settings *and* supported by the backend
    rig_debug(RIG_DEBUG_TRACE,
              "%s: async_data_enable=%d, async_data_supported=%d\n", __func__,
              rs->async_data_enabled, caps->async_data_supported);
    rs->async_data_enabled = rs->async_data_enabled && caps->async_data_supported;

    if (strlen(rp->pathname) > 0)
    {
        char hoststr[256], portstr[6];
        status = parse_hoststr(rp->pathname, sizeof(rp->pathname),
                               hoststr, portstr);

        if (status == RIG_OK) { is_network = 1; }
    }

#if 0
    // determine if we have a network address
    //
    is_network |= sscanf(rp->pathname, "%u.%u.%u.%u:%u", &net1, &net2,
                         &net3, &net4, &port) == 5;
    is_network |= sscanf(rp->pathname, ":%u", &port) == 1;
    is_network |= sscanf(rp->pathname, "%u::%u:%u:%u:%u:%u", &net1, &net2,
                         &net3, &net4, &net5, &port) == 6;
    is_network |= sscanf(rp->pathname, "%u:%u:%u:%u:%u:%u:%u:%u:%u", &net1,
                         &net2, &net3, &net4, &net5, &net6, &net7, &net8, &port) == 9;

    // if we haven't met one of the condition above then we must have a hostname
    if (!is_network && (token = strtok_r(rp->pathname, ":", &strtokp)))
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: token1=%s\n", __func__, token);
        token = strtok_r(strtokp, ":", &strtokp);

        if (token)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: token2=%s\n",  __func__, token);

            if (sscanf(token, "%u", &port)) { is_network |= 1; }
        }
    }

#endif

    /* A backend that manages its own transport (RIG_PORT_CUSTOM, e.g. the Icom
     * network backend's multi-socket session) or has no port (RIG_PORT_NONE) must
     * not have its explicit port_type overridden by the pathname-based heuristic. */
    if (is_network && rp->type.rig != RIG_PORT_NONE
            && rp->type.rig != RIG_PORT_CUSTOM)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: using network address %s\n", __func__,
                  rp->pathname);
        rp->type.rig = RIG_PORT_NETWORK;

        if (is_smartsdr_slice(rig->caps->rig_model))
        {
            /* Allow 127.0.0.1:<port> for local TCP simulators (e.g. simflex). */
            if (strstr(rp->pathname, "127.0.0.1") != NULL
                    && strchr(rp->pathname, ':') == NULL)
            {
                rig_debug_clear();
                rig_debug(RIG_DEBUG_ERR,
                          "%s: Do not use 127.0.0.1 for SmartSDR.  Network Server entry needs to be the Radio's IP address, no port necessary\n",
                          __func__);
                return -RIG_EINVAL;
            }
        }

        if (RIG_BACKEND_NUM(rig->caps->rig_model) == RIG_ICOM)
        {
            // Xiegu X6100 does TCP and does not support UDP spectrum that I know of
#if 0
            if (rig->caps->rig_model != RIG_MODEL_X6100)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s(%d): Icom rig UDP network enabled\n", __FILE__,
                          __LINE__);
                rp->type.rig = RIG_PORT_UDP_NETWORK;
            }

#endif
        }
    }

    rig_comm_status_store(rs, RIG_COMM_STATUS_CONNECTING);

    rp->fd = -1;

    if (rp->type.rig == RIG_PORT_SERIAL)
    {
        if (rp->parm.serial.rts_state != RIG_SIGNAL_UNSET
                && rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot set RTS with hardware handshake \"%s\"\n",
                      __func__,
                      rp->pathname);
            RETURNFUNC2(-RIG_ECONF);
        }

        if ('\0' == pttp->pathname[0]
                || !strcmp(pttp->pathname, rp->pathname))
        {
            /* check for control line conflicts */
            if (rp->parm.serial.rts_state != RIG_SIGNAL_UNSET
                    && pttp->type.ptt == RIG_PTT_SERIAL_RTS)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: cannot set RTS with PTT by RTS \"%s\"\n",
                          __func__,
                          rp->pathname);
                RETURNFUNC2(-RIG_ECONF);
            }

            if (rp->parm.serial.dtr_state != RIG_SIGNAL_UNSET
                    && pttp->type.ptt == RIG_PTT_SERIAL_DTR)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: cannot set DTR with PTT by DTR \"%s\"\n",
                          __func__,
                          rp->pathname);
                RETURNFUNC2(-RIG_ECONF);
            }
        }
    }

    status = port_open(rp);

    if (status < 0)
    {
        //rig_debug(RIG_DEBUG_VERBOSE, "%s: rs->comm_state==0?=%d\n", __func__, rs->comm_state);
        rs->comm_state = 0;
        rig_comm_status_store(rs, RIG_COMM_STATUS_ERROR);
        RETURNFUNC2(status);
    }

    switch (pttp->type.ptt)
    {
    case RIG_PTT_NONE:
    case RIG_PTT_RIG:
    case RIG_PTT_RIG_MICDATA:
        break;

    case RIG_PTT_SERIAL_RTS:
    case RIG_PTT_SERIAL_DTR:
        if (pttp->pathname[0] == '\0'
                && rp->type.rig == RIG_PORT_SERIAL)
        {
            strcpy(pttp->pathname, rp->pathname);
        }

        if (!strcmp(pttp->pathname, rp->pathname))
        {
            pttp->fd = rp->fd;

            /* Needed on Linux because the serial port driver sets RTS/DTR
               on open - only need to address the PTT line as we offer
               config parameters to control the other (dtr_state &
               rts_state) */
            if (pttp->type.ptt == RIG_PTT_SERIAL_DTR)
            {
                status = ser_set_dtr(pttp, 0);
            }

            if (pttp->type.ptt == RIG_PTT_SERIAL_RTS)
            {
                status = ser_set_rts(pttp, 0);
            }
        }
        else
        {
            pttp->fd = ser_open(pttp);

            if (pttp->fd < 0)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: cannot open PTT device \"%s\"\n",
                          __func__,
                          pttp->pathname);
                status = -RIG_EIO;
            }

            if (RIG_OK == status
                    && (pttp->type.ptt == RIG_PTT_SERIAL_DTR
                        || pttp->type.ptt == RIG_PTT_SERIAL_RTS))
            {
                /* Needed on Linux because the serial port driver sets
                   RTS/DTR high on open - set both low since we offer no
                   control of the non-PTT line and low is better than
                   high */
                status = ser_set_dtr(pttp, 0);

                if (RIG_OK == status)
                {
                    status = ser_set_rts(pttp, 0);
                }
            }

            ser_close(pttp);
        }

        break;

    case RIG_PTT_PARALLEL:
        pttp->fd = par_open(pttp);

        if (pttp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open PTT device \"%s\"\n",
                      __func__,
                      pttp->pathname);
            status = -RIG_EIO;
        }
        else
        {
            par_ptt_set(pttp, RIG_PTT_OFF);
        }

        break;

    case RIG_PTT_CM108:
        pttp->fd = cm108_open(pttp);

        strncpy(rp->pathname, DEFAULT_CM108_PORT, HAMLIB_FILPATHLEN);

        if (rp->parm.cm108.ptt_bitnum == 0)
        {
            rp->parm.cm108.ptt_bitnum = DEFAULT_CM108_PTT_BITNUM;
            pttp->parm.cm108.ptt_bitnum = DEFAULT_CM108_PTT_BITNUM;
        }

        if (pttp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open PTT device \"%s\"\n",
                      __func__,
                      pttp->pathname);
            status = -RIG_EIO;
        }
        else
        {
            cm108_ptt_set(pttp, RIG_PTT_OFF);
        }

        break;

    case RIG_PTT_GPIO:
    case RIG_PTT_GPION:
        pttp->fd = gpio_open(pttp, 1, RIG_PTT_GPION == pttp->type.ptt ? 0 : 1);

        if (pttp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open PTT device \"GPIO%s\"\n",
                      __func__,
                      pttp->pathname);
            status = -RIG_EIO;
        }
        else
        {
            gpio_ptt_set(pttp, RIG_PTT_OFF);
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unsupported PTT type %d\n",
                  __func__,
                  pttp->type.ptt);
        status = -RIG_ECONF;
    }

    switch (dcdp->type.dcd)
    {
    case RIG_DCD_NONE:
    case RIG_DCD_RIG:
        break;

    case RIG_DCD_SERIAL_DSR:
    case RIG_DCD_SERIAL_CTS:
    case RIG_DCD_SERIAL_CAR:
        if (dcdp->pathname[0] == '\0'
                && rp->type.rig == RIG_PORT_SERIAL)
        {
            strcpy(dcdp->pathname, rp->pathname);
        }

        if (strcmp(dcdp->pathname, rp->pathname) == 0)
        {
            dcdp->fd = rp->fd;
        }
        else
        {
            dcdp->fd = ser_open(dcdp);
        }

        if (dcdp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open DCD device \"%s\"\n",
                      __func__,
                      dcdp->pathname);
            status = -RIG_EIO;
        }

        break;

    case RIG_DCD_PARALLEL:
        dcdp->fd = par_open(dcdp);

        if (dcdp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open DCD device \"%s\"\n",
                      __func__,
                      dcdp->pathname);
            status = -RIG_EIO;
        }

        break;

    case RIG_DCD_GPIO:
    case RIG_DCD_GPION:
        dcdp->fd = gpio_open(dcdp, 0,
                             RIG_DCD_GPION == dcdp->type.dcd ? 0 : 1);

        if (dcdp->fd < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot open DCD device \"GPIO%s\"\n",
                      __func__,
                      dcdp->pathname);
            status = -RIG_EIO;
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unsupported DCD type %d\n",
                  __func__,
                  dcdp->type.dcd);
        status = -RIG_ECONF;
    }

    if (status < 0)
    {
        rig_close_ports(rig);
        rig_comm_status_store(rs, RIG_COMM_STATUS_ERROR);
        RETURNFUNC2(status);
    }

    pthread_mutex_lock(&rig->private_addr->morse_fifo_mutex);
    __atomic_store_n(&rig->private_addr->morse_closing, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&rig->private_addr->morse_fifo_mutex);
    __atomic_store_n(&rs->comm_state, 1, __ATOMIC_RELEASE);
    rig_debug(RIG_DEBUG_VERBOSE, "%s: %p rs->comm_state==1?=%d\n", __func__,
              &rs->comm_state,
              rs->comm_state);

    // The wait is for the rig port, which port_open() does not open for RIG_PORT_NONE
    if (rp->type.rig != RIG_PORT_NONE)
    {
        hl_usleep(100 *
                  1000); // wait a bit after opening to give some serial ports time
    }


    /*
     * Maybe the backend has something to initialize
     * In case of failure, just close down and report error code.
     */
    int retry_save = rp->retry;
    rp->retry = 0;

    if (caps->rig_open != NULL)
    {
        /* Custom transports open in the backend; K4 restores stream accounting
         * there before any query on a reopened connection. */
        int probe_after_open = rp->type.rig == RIG_PORT_CUSTOM
                               || caps->rig_model == RIG_MODEL_K4;

        if (!probe_after_open && !backend_negotiates)
        {
            rig_open_check_powerstat(rig, skip_init);
        }

        status = caps->rig_open(rig);

        if (status != RIG_OK)
        {
            rig_open_unwind(rig, status, retry_save, 0);
            RETURNFUNC2(status);
        }

        if (probe_after_open && !backend_negotiates)
        {
            rig_open_check_powerstat(rig, skip_init);
        }
    }

    /* Trigger the initial current VFO retrieval. */

    if (backend_negotiates)
    {
        rig_set_current_vfo_state(rig, RIG_VFO_CURR);
        rig_invalidate_cache_vfo(rig);
        rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_NONE, RIG_VFO_NONE);
        rig_set_cache_ptt(rig, RIG_PTT_OFF);
        rig_invalidate_cache(rig);
    }
    else if (caps->get_vfo && rig_get_vfo(rig, &current_vfo) == RIG_OK)
    {
        rig_set_vfo_state(rig, current_vfo, current_vfo);
    }
    else
    {
        // No get_vfo available, so set some sensible defaults
        rig_set_tx_vfo_state(rig, RIG_VFO_TX);

        // If we haven't gotten the VFO by now we will default to VFO_CURR
        if (rig_get_current_vfo_state(rig) == RIG_VFO_NONE)
        {
            rig_set_current_vfo_state(rig, RIG_VFO_CURR);
        }

        rig_get_cache_routing_snapshot(rig, &routing);
        rig_debug(RIG_DEBUG_TRACE, "%s: vfo_curr=%s, tx_vfo=%s\n", __func__,
                  rig_strvfo(routing.current_vfo),
                  rig_strvfo(routing.tx_vfo));

        if (rig->caps->set_vfo == NULL)
        {
            // for non-Icom rigs if there's no set_vfo then we need to set one
            rig_set_current_vfo_state(
                rig, vfo_fixup_current(rig, RIG_VFO_A));
            rig_debug(RIG_DEBUG_TRACE, "%s: No set_vfo function rig so default vfo=%s\n",
                      __func__, rig_strvfo(rig_get_current_vfo_state(rig)));
        }
        else
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: default vfo = %s\n", __func__,
                      rig_strvfo(rig_get_current_vfo_state(rig)));
        }
    }

    if (!backend_negotiates)
    {
        rig_get_cache_routing_snapshot(rig, &routing);
        rig_observe_current_vfo(rig, routing.current_vfo);
    }

    if (skip_init)
    {
        add_opened_rig(rig);
        RETURNFUNC2(RIG_OK);
    }

    status = rig_async_data_handler_start(rig, thread_start);

    if (status < 0)
    {
        rig_open_unwind(rig, status, retry_save, 1);
        RETURNFUNC2(status);
    }

    // Some models don't support CW so don't need morse handler
    if (rig->caps->send_morse)
    {
        status = rig_morse_data_handler_start(rig, thread_start);

        if (status < 0)
        {
            rig_open_unwind(rig, status, retry_save, 1);
            RETURNFUNC2(status);
        }
    }

    if (rs->auto_disable_screensaver)
    {
        // try to turn off the screensaver if possible
        // don't care about the return here...it's just a nice-to-have
        parm_value.i = 0;
        HAMLIB_TRACE;
        rig_set_parm(rig, RIG_PARM_SCREENSAVER, parm_value);
    }

    // read frequency, mode and split to update internal status
    // don't care about the command return values here -- if they don't succeed, so be it
    freq_t freq;

    if (!backend_negotiates && rig->caps->get_freq
            && rig_has_independent_main_sub_vfos(rig))
    {
        /* A letter request may select a different register or exit memory. */
        rig_get_freq(rig, RIG_VFO_CURR, &freq);
    }
    else if (!backend_negotiates && rig->caps->get_freq)
    {
        vfo_t myvfo = RIG_VFO_A;

        if (ICOM_EXCEPTIONS) { myvfo = RIG_VFO_MAIN_A; }

        if ((STATE(rig)->vfo_list & RIG_VFO_VFO) == RIG_VFO_VFO) { myvfo = RIG_VFO_VFO; }

        retval = rig_get_freq(rig, myvfo, &freq);

        if (retval == RIG_OK && rig->caps->rig_model != RIG_MODEL_F6K && ((STATE(rig)->vfo_list & RIG_VFO_VFO) == RIG_VFO_VFO))
        {
            split_t split = RIG_SPLIT_OFF;
            vfo_t tx_vfo = RIG_VFO_NONE;
            myvfo = RIG_VFO_B;

            if (ICOM_EXCEPTIONS) { myvfo = RIG_VFO_MAIN_B; }

            rig_get_freq(rig, myvfo, &freq);
            rig_get_split_vfo(rig, RIG_VFO_RX, &split, &tx_vfo);
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): Current split=%d, tx_vfo=%s\n", __func__,
                      __LINE__, split, rig_strvfo(tx_vfo));
            rmode_t mode;
            pbwidth_t width = 2400; // use 2400Hz as default width

            if (rig->caps->get_mode)
            {
                myvfo = RIG_VFO_A;

                if (ICOM_EXCEPTIONS) { myvfo = RIG_VFO_MAIN_A; }


                rig_get_mode(rig, myvfo, &mode, &width);

                if (split)
                {
                    myvfo = RIG_VFO_B;

                    if (ICOM_EXCEPTIONS) { myvfo = RIG_VFO_MAIN_A; }

                    rig_debug(RIG_DEBUG_VERBOSE, "xxxsplit=%d\n", split);
                    HAMLIB_TRACE;
                    rig_get_mode(rig, myvfo, &mode, &width);
                }
            }
        }
    }

    rp->retry = retry_save;

    int timesave = rs->timeout;
    rs->timeout = 0;
    rig_flush_force(rp, 1);
    rs->timeout = timesave;

    enum multicast_item_e items = RIG_MULTICAST_POLL | RIG_MULTICAST_TRANSCEIVE
                                  | RIG_MULTICAST_SPECTRUM;
    retval = network_multicast_publisher_start(rig, rs->multicast_data_addr,
             rs->multicast_data_port, items);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: network_multicast_publisher_start failed: %.23000s\n",
                  __FILE__,
                  rigerror(retval));
        // we will consider this non-fatal for now
    }

    retval = network_multicast_receiver_start(rig, rs->multicast_cmd_addr,
             rs->multicast_cmd_port);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: network_multicast_receiver_start failed: %.23000s\n",
                  __FILE__,
                  rigerror(retval));
        // we will consider this non-fatal for now
    }

    retval = rig_poll_routine_start(rig);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig_poll_routine_start failed: %.23000s\n", __FILE__,
                  rigerror(retval));
        // we will consider this non-fatal for now
    }

    if (!backend_negotiates) { rig_comm_status_store(rs, RIG_COMM_STATUS_OK); }

    /* Initialize streaming subsystem state — unless the backend already
     * created it from its rig_open hook by publishing session caps
     * (stream_set_session_caps creates the state on first use). */
    if (rs->stream_state == NULL
            && rig_stream_state_init((struct rig_stream_state **)&rs->stream_state)
            != 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: stream state init failed\n", __func__);
        /* Non-fatal — streaming just won't be available */
    }

    add_opened_rig(rig);

    RETURNFUNC2(RIG_OK);
}

/**
 * \brief open the communication to the rig
 * \param rig   The #RIG handle of the radio to be opened
 *
 * Opens communication to a radio which \a RIG handle has been passed
 * by argument.  On a rig that is already open it stops the asynchronous
 * reader and the Morse thread, closes the ports and returns -RIG_EINVAL, so
 * that the next rig_open() starts over.  It waits for that reader to stop,
 * also while the reader runs a callback, so the caller must not hold a lock
 * that the callback needs to finish (on Android, where Hamlib cannot cancel
 * a thread, the callback has to return).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \retval -RIG_EINVAL   \a rig is NULL or inconsistent, or the call comes from
 * a callback run by the reader thread that rig_open() starts for asynchronous
 * data (nothing changes then).
 * \retval -RIG_ENIMPL   port type communication is not implemented yet.
 *
 * \sa rig_init(), rig_close()
 */
int HAMLIB_API rig_open(RIG *rig)
{
    return rig_open_with_thread_start(rig, start_pthread);
}


/**
 * \brief close the communication to the rig
 * \param rig   The #RIG handle of the radio to be closed
 *
 * Closes communication to a radio which \a RIG handle has been passed
 * by argument that was previously open with rig_open().
 *
 * Called from a callback run by the reader thread that rig_open() starts for
 * asynchronous data, it returns -RIG_EINVAL and changes nothing.  Otherwise it
 * waits for that reader to stop, also while the reader runs a callback, so
 * the caller must not hold a lock that the callback needs to finish (on
 * Android, where Hamlib cannot cancel a thread, the callback has to return).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_cleanup(), rig_open()
 */
int HAMLIB_API rig_close(RIG *rig)
{
    const struct rig_caps *caps;
    struct rig_state *rs;

    if (!rig || !rig->caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    /* Before any logging, as in rig_open() */
    if (called_by_own_reader(rig))
    {
        return -RIG_EINVAL;
    }

    caps = rig->caps;
    rs = STATE(rig);

    if (!rs->comm_state)
    {
        return -RIG_EINVAL;
    }

    remove_opened_rig(rig);

    rig_comm_status_store(rs, RIG_COMM_STATUS_DISCONNECTED);

    /* The reader may hold the debug lock. Cancel it before logging or
     * waiting for any other worker that might log. */
    async_data_handler_stop(rig);
    ENTERFUNC;

    pthread_mutex_lock(&rig->private_addr->morse_fifo_mutex);
    __atomic_store_n(&rig->private_addr->morse_closing, 1, __ATOMIC_RELEASE);
    rig->private_addr->morse_fifo_accepting = 0;
    pthread_mutex_unlock(&rig->private_addr->morse_fifo_mutex);

    if (rs->morse_data_handler_priv_data)
    {
        morse_data_handler_stop(rig);
    }

    morse_stop_begin(rig);
    morse_stop_request(rig);

    rig_poll_routine_stop(rig);
    network_multicast_receiver_stop(rig);
    network_multicast_publisher_stop(rig);

    /* Streams go first, before the backend closes and before the ports do.
     * Their threads run on backend resources, so a backend that releases
     * anything in rig_close would be pulling it out from under a thread that
     * is still reading it; and a stream_close that has to tell the radio to
     * stop needs the link it is told over to still be open. */
    if (rs->stream_state)
    {
        rig_stream_state_cleanup(rs->stream_state);
        rs->stream_state = NULL;
    }

    LOCK(1);
    port_cleanup_async(RIGPORT(rig));

    // Let the backend say 73 to the rig.
    // and ignore the return code.
    if (caps->rig_close)
    {
        caps->rig_close(rig);
    }


    rig_close_ports(rig);

    // zero split so it will allow it to be set again on open for rigctld
    rig_set_cache_split(rig, RIG_SPLIT_OFF, RIG_VFO_NONE);
    __atomic_store_n(&rs->comm_state, 0, __ATOMIC_RELEASE);
    morse_stop_end(rig);
    LOCK(0);

    RETURNFUNC(RIG_OK);
}


/**
 * \brief release a rig handle and free associated memory
 * \param rig   The #RIG handle of the radio to be closed
 *
 * Releases a rig struct which port has eventually been closed already
 * with rig_close().  Called from a callback run by the reader thread that
 * rig_open() starts for asynchronous data, it returns -RIG_EINVAL and frees
 * nothing.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_init(), rig_close()
 */
int HAMLIB_API rig_cleanup(RIG *rig)
{
    if (!rig || !rig->caps)
    {
        return (-RIG_EINVAL);
    }

    if (called_by_own_reader(rig))
    {
        return -RIG_EINVAL;
    }

    /*
     * check if they forgot to close the rig
     */
    if (STATE(rig)->comm_state)
    {
        rig_close(rig);
    }

    /*
     * basically free up the priv struct
     */
    if (rig->caps->rig_cleanup)
    {
        rig->caps->rig_cleanup(rig);
    }

    //pthread_mutex_destroy(&STATE(rig)->api_mutex);

    /* Release all buffers, and the rig_struct itself */
    vaporize(rig);

    return (RIG_OK);
}

/**
 * \brief timeout (secs) to stop rigctld when VFO is manually changed
 * \param rig   The rig handle
 * \param seconds    The timeout to set to
 *
 * timeout seconds to stop rigctld when VFO is manually changed
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_twiddle()
 */
int HAMLIB_API rig_set_twiddle(RIG *rig, int seconds)
{
    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    STATE(rig)->twiddle_timeout = seconds;

    RETURNFUNC(RIG_OK);
}

/**
 * \brief For GPredict to avoid reading frequency on uplink VFO
 * \param rig   The rig handle
 * \param val   1=Ignore Sub, 2=Ignore Main
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 */
int HAMLIB_API rig_set_uplink(RIG *rig, int val)
{
    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    STATE(rig)->uplink = val;

    RETURNFUNC(RIG_OK);
}


/**
 * \brief get the twiddle timeout value (secs)
 * \param rig   The rig handle
 * \param seconds    The timeout value
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_twiddle()
 */
int HAMLIB_API rig_get_twiddle(RIG *rig, int *seconds)
{
    if (CHECK_RIG_ARG(rig) || !seconds)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps or seconds is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    *seconds = STATE(rig)->twiddle_timeout;
    RETURNFUNC(RIG_OK);
}

// detect if somebody is twiddling the VFO
// indicator is last set freq doesn't match current freq
// so we have to query freq every time we set freq or vfo to handle this
static int twiddling(RIG *rig)
{
    const struct rig_caps *caps;
    struct rig_state *rs = STATE(rig);

    if (rs->twiddle_timeout == 0) { return 0; } // don't detect twiddling

    ENTERFUNC2;
    caps = rig->caps;

    if (caps->get_freq)    // gotta have get_freq of course
    {
        freq_t curr_freq = 0;
        int retval2;
        int elapsed;

        HAMLIB_TRACE;
        retval2 = caps->get_freq(rig, RIG_VFO_CURR, &curr_freq);

        if (retval2 == RIG_OK && rs->current_freq != curr_freq)
        {
            rig_debug(RIG_DEBUG_TRACE,
                      "%s: Somebody twiddling the VFO? last_freq=%.0f, curr_freq=%.0f\n", __func__,
                      rs->current_freq, curr_freq);

            if (rs->current_freq == 0)
            {
                rs->current_freq = curr_freq;
                RETURNFUNC2(0); // not twiddling as first time freq is being set
            }

            rs->twiddle_time = time(NULL); // update last twiddle time
            rs->current_freq = curr_freq; // we have a new freq to remember
            rig_set_cache_freq(rig, RIG_VFO_CURR, curr_freq);
        }

        elapsed = time(NULL) - rs->twiddle_time;

        if (elapsed < rs->twiddle_timeout)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: Twiddle elapsed < %d, elapsed=%d\n", __func__,
                      rs->twiddle_timeout, elapsed);
            rs->twiddle_state = TWIDDLE_ON; // gets turned off in rig_set_freq;
            RETURNFUNC2(1); // would be better as error but other software won't handle it
        }
    }

    RETURNFUNC2(0);
}

#include "band_changed.c"

// for rigs that do not have targetable VFO
// skip setting frequency on the non-active vfo
// this allow gpredict to work correctly on these rigs
// but we might have trou
static int skip_freq(RIG *rig, vfo_t vfo)
{
    struct rig_state *rs = STATE(rig);
    struct rig_cache_routing_snapshot routing;
    int retval = 0;

    rig_get_cache_routing_snapshot(rig, &routing);

    // if option is not select do not skip
    // WSJT-X needs set all the time....gpredict can skip
    // This is due to their behavior...WSJT-X sets TX VFO before PTT
    // gpredict needs to set Doppler all the time so causes VFO flashing on rigs without TARGETABLE_FREQ
    if (rs->freq_skip == 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: not skipping set_freq on vfo %s\n", __func__,
                  rig_strvfo(vfo));
        return 0;
    }

    if (routing.ptt && routing.split
            && ((rig->caps->targetable_vfo & RIG_TARGETABLE_FREQ) == 0)
            && (vfo == RIG_VFO_RX || vfo == routing.rx_vfo))
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: skip setting frequency on RX vfo when PTT is on\n", __func__);
        retval = 1;
    }

    if ((!routing.ptt) && routing.split
            && ((rig->caps->targetable_vfo & RIG_TARGETABLE_FREQ) == 0)
            && (vfo == RIG_VFO_TX || vfo == routing.tx_vfo))
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: skip setting frequency on TX vfo when PTT is not on\n", __func__);
        retval = 1;
    }

    return retval;
}


static double freq_last_two_digits(freq_t freq)
{
    return fmod(trunc(freq), 100.0);
}

/* A failed CAT transaction can still have changed the K4's PTT state.
 * Only a fresh observation can make the cached value usable again. */
static int reconcile_k4_ptt(RIG *rig)
{
    if (!rig_is_k4_family(rig)) { return RIG_OK; }

    struct rig_cache_routing_snapshot routing;
    rig_get_cache_routing_snapshot(rig, &routing);
    if (!routing.ptt_pending) { return RIG_OK; }

    ptt_t observed;
    return rig_get_ptt(rig, RIG_VFO_CURR, &observed);
}

/* PTT can change the active K4 VFO without changing split. Resolve CURR
 * on demand so keying and explicit A/B requests need no extra CAT traffic. */
static int refresh_k4_current_vfo(RIG *rig, vfo_t *vfo)
{
    if (*vfo != RIG_VFO_CURR || !rig_is_k4_family(rig))
    {
        return RIG_OK;
    }

    vfo_t observed;
    int age, timeout;
    rig_get_cached_vfo(rig, &observed, &age, &timeout);
    if (observed != RIG_VFO_NONE) { return RIG_OK; }
    return rig_get_vfo(rig, vfo);
}

/**
 * \brief set the frequency of the target VFO
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param freq  The frequency to set to
 *
 * Sets the frequency of the target VFO.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_freq()
 */
#if BUILTINFUNC
#undef rig_set_freq
int rig_set_freq(RIG *rig, vfo_t vfo, freq_t freq, const char *func)
#define rig_set_freq(r,v,f) rig_set_freq(r,v,f,__builtin_FUNCTION())
#else
int rig_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
#endif
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    struct rig_state *rs;
    int retcode;
    freq_t freq_new = freq;
    vfo_t vfo_save;
    static int last_band = -1;
    int curr_band;
    int band_changing = 0;
    freq_t cached_freq;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    if (!isfinite(freq)) { return -RIG_EINVAL; }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }
    retcode = refresh_k4_current_vfo(rig, &vfo);
    if (retcode != RIG_OK) { return retcode; }

    rs = STATE(rig);
    rig_get_cache_routing_snapshot(rig, &routing);

    curr_band = rig_get_band(rig, freq, -1);

    bool change_tx_band = routing.tx_vfo == vfo && curr_band != last_band;
    bool k4 = rig_is_k4_family(rig);
    if (k4 && routing.ptt)
    {
        /* Another handle can change last_band. Check the frequency of
         * this transmitter and preserve its target across unkeying. */
        vfo_t tx = routing.tx_vfo;
        if (rig->caps->rig_model == RIG_MODEL_K4NET)
        {
            /* A network session can key before its first routing query. */
            split_t split;
            retcode = rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx);
            if (retcode != RIG_OK) { return retcode; }
            if (tx != RIG_VFO_A && tx != RIG_VFO_B) { return -RIG_ENTARGET; }
            if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO)
            {
                retcode = rig_get_vfo(rig, &vfo);
                if (retcode != RIG_OK) { return retcode; }
            }
        }
        if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO) { vfo = routing.current_vfo; }
        if (vfo == RIG_VFO_MAIN) { vfo = RIG_VFO_A; }
        if (vfo == RIG_VFO_SUB) { vfo = RIG_VFO_B; }
        if (vfo == RIG_VFO_TX || vfo == tx)
        {
            if (tx != RIG_VFO_A && tx != RIG_VFO_B) { return -RIG_ENTARGET; }
            freq_t previous = 0;
            rig_get_cache_freq(rig, tx, &previous, NULL);
            change_tx_band = !previous || rig_get_band(rig, previous, -1) != curr_band;
            vfo = tx;
        }
    }

    if (change_tx_band)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: band changing to %s\n", __func__,
                  rig_get_band_str(rig, curr_band, 0));
        band_changing = 1;

        if (routing.ptt)
        {
            retcode = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF);
            if (k4 && retcode != RIG_OK)
            {
                /* A retry must still require a successful release. */
                return retcode;
            }
            hl_usleep(200); // make sure PTT is off
        }

        last_band = curr_band;
    }

    ELAPSED1;
    ENTERFUNC;
    LOCK(1);
    rig_get_cache_routing_snapshot(rig, &routing);


#if BUILTINFUNC
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, freq=%.0f, called from %s\n",
              __func__,
              rig_strvfo(vfo), freq, func);
#else
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, freq=%.0f\n", __func__,
              rig_strvfo(vfo), freq);
#endif

    if (rs->doppler == 0)
    {
        int last_two_digits = (int)freq_last_two_digits(freq);

        if (vfo == RIG_VFO_A || vfo == RIG_VFO_MAIN || (vfo == RIG_VFO_CURR
                && routing.current_vfo == RIG_VFO_A))
        {
            rig_get_cache_freq(rig, RIG_VFO_A, &cached_freq, NULL);

            if (cached_freq != freq && last_two_digits % 10 != 0
                    && last_two_digits != 55)
            {
                rs->doppler = 1;
                rig_debug(RIG_DEBUG_VERBOSE,
                          "%s(%d): potential doppler detected because old freq %f != new && new freq has 1Hz or such values\n",
                          __func__, __LINE__, cached_freq);
            }

            freq += rs->offset_vfoa;
        }
        else if (vfo == RIG_VFO_B || vfo == RIG_VFO_SUB || (vfo == RIG_VFO_CURR
                 && routing.current_vfo == RIG_VFO_B))
        {
            rig_get_cache_freq(rig, RIG_VFO_B, &cached_freq, NULL);

            if (cached_freq != freq && last_two_digits % 10 != 0
                    && last_two_digits != 55)
            {
                rs->doppler = 1;
                rig_debug(RIG_DEBUG_VERBOSE,
                          "%s(%d): potential doppler detected because old freq %f != new && new freq has 1Hz or such values\n",
                          __func__, __LINE__, cached_freq);
            }

            freq += rs->offset_vfob;
        }
    }

    if (vfo == RIG_VFO_A || vfo == RIG_VFO_MAIN) { freq += rs->offset_vfoa; }
    else if (vfo == RIG_VFO_B || vfo == RIG_VFO_SUB) { freq += rs->offset_vfob; }

    if (rs->twiddle_state == TWIDDLE_ON)
    {
        // we keep skipping set_freq while the vfo knob is in motion
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: Twiddle on so skipping this set_freq request one time\n", __func__);
        rs->twiddle_state = TWIDDLE_OFF;
    }

    caps = rig->caps;

    if (rs->lo_freq != 0.0)
    {
        freq -= rs->lo_freq;
    }


    if (rs->vfo_comp != 0.0)
    {
        freq += (freq_t)((double)rs->vfo_comp * freq);
    }

    if (caps->set_freq == NULL)
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    vfo_save = rig_get_current_vfo_state(rig);
    vfo = vfo_fixup_current(rig, vfo);

    bool independent = rig_has_independent_main_sub_vfos(rig);

    if (vfo == RIG_VFO_CURR && !independent)
    {
        vfo = vfo_save;
    }

    if (skip_freq(rig, vfo))
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(RIG_OK);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_FREQ)
            || vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig))
    {
        if (twiddling(rig))
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: Ignoring set_freq due to VFO twiddling\n",
                      __func__);

            if (!independent && !k4
                    && vfo != vfo_save && vfo != RIG_VFO_CURR)
            {
                HAMLIB_TRACE;
                rig_set_vfo(rig, vfo_save);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(
                RIG_OK); // would be better as error but other software won't handle errors
        }

        rig_debug(RIG_DEBUG_TRACE, "%s: TARGETABLE_FREQ vfo=%s\n", __func__,
                  rig_strvfo(vfo));
        int retry = 3;
        freq_t tfreq = 0;

        do
        {
            retcode = caps->set_freq(rig, vfo, freq);

            if (band_changing)
            {
                rig_band_changed(rig, curr_band);
            }

            // disabling the freq check as of 2023-06-02
            // seems unnecessary and slows down rigs unnecessarily
            tfreq = freq;

            // some rig will return -RIG_ENTARGET if cannot set ptt while transmitting
            // we will just return RIG_OK and the frequency set will be ignored
            if (!independent && retcode == -RIG_ENTARGET) { LOCK(0); RETURNFUNC(RIG_OK); }

            if (retcode != RIG_OK)
            {
                if (independent) { rig_set_cache_freq(rig, vfo, 0); }

                LOCK(0);
                RETURNFUNC(retcode);
            }

            // Unidirectional rigs do not reset cache
            if (rig->caps->rig_model != RIG_MODEL_FT736R)
            {
                rig_set_cache_freq(rig, vfo, (freq_t)0);
            }

#if 0 // this verification seems to be causing bad behavior on some rigs

            if (caps->get_freq)
            {
                retcode = rig_get_freq(rig, vfo, &tfreq);

                // WSJT-X does a 55Hz check so we can stop early if that's the case
                if ((long long)freq % 100 == 55) { retry = 0; }

                if (retcode != RIG_OK) { LOCK(0); RETURNFUNC(retcode); }

                if (tfreq != freq)
                {
                    hl_usleep(50 * 1000);
                    rig_debug(RIG_DEBUG_WARN,
                              "%s: freq not set correctly?? got %.0f asked for %.0f, retry=%d\n", __func__,
                              (double)tfreq, (double)freq, retry);
                }
            }
            else { retry = 0; }

            tfreq = freq;
#endif
        }
        while (tfreq != freq && retry-- > 0);

        if (retry == 0 && tfreq != freq)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: unable to set frequency!!, asked for %.0f, got %.0f\n", __func__, freq,
                      tfreq);
        }
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: not a TARGETABLE_FREQ vfo=%s\n", __func__,
                  rig_strvfo(vfo));

        // The ID-5100 cannot report its current A/B side, so an unknown side
        // cannot be restored after a targeted write.
        if (rig->caps->rig_model == RIG_MODEL_ID5100 &&
                (vfo_save == RIG_VFO_CURR || vfo_save == RIG_VFO_NONE))
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENTARGET);
        }

        if (!caps->set_vfo)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENAVAIL);
        }

        retcode = rig_set_vfo(rig, vfo);

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: set_vfo failed: %.23000s\n", __func__,
                      rigerror(retcode));
            if (independent)
            {
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(retcode);
            }
        }


        if (twiddling(rig))
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: Ignoring set_freq due to VFO twiddling\n",
                      __func__);

            if (!k4
                    && vfo != vfo_save && vfo != RIG_VFO_CURR)
            {
                HAMLIB_TRACE;
                rig_set_vfo(rig, vfo_save);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(
                RIG_OK); // would be better as error but other software won't handle errors
        }

        HAMLIB_TRACE;

        if (band_changing) { rig_band_changed(rig, curr_band); }

        retcode = caps->set_freq(rig, vfo, freq);
    }

    if (retcode == RIG_OK && caps->get_freq != NULL)
    {

        /* Some rigs round the requested frequency. SmartSDR can report
         * a correction before the reply even on a 100 Hz boundary.
         * Its getter reads that state without sending another query. */
        bool slice = is_smartsdr_slice(rs->rig_model);

        if (freq > 100e6 || freq_last_two_digits(freq) != 0.0
                || slice)
        {
            // some rigs we can skip this check for speed sake
            if (rs->rig_model == RIG_MODEL_MALACHITE)
            {
                rig_set_cache_freq(rig, vfo, freq);
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(RIG_OK);
            }

            // Unidirectional rigs do not reset cache
            if (independent || slice)
            {
                rig_set_cache_freq(rig, vfo, 0);
            }
            else if (rig->caps->rig_model != RIG_MODEL_FT736R)
            {
                rig_set_cache_freq(rig, RIG_VFO_ALL, (freq_t)0);
            }

            HAMLIB_TRACE;

            retcode = rig_get_freq(rig, vfo, &freq_new);

            if (retcode != RIG_OK)
            {
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(retcode);
            }
        }

        if (freq_new != freq)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: Asked freq=%.0f, got freq=%.0f\n", __func__,
                      freq,
                      freq_new);
        }

    }

    // update our current freq too
    if (vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig)) { rs->current_freq = freq_new; }

    if (retcode == RIG_OK || !independent)
    {
        rig_set_cache_freq(rig, vfo, freq_new);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s, save=%s\n", __func__, rig_strvfo(vfo), rig_strvfo(vfo_save));
    /* K4 FA/FB writes never select a VFO. Restoring the prior emulated
     * selection would republish the transmit VFO after release. */
    if (!k4 && vfo != vfo_save && vfo != RIG_VFO_CURR
            && !(independent && (caps->targetable_vfo & RIG_TARGETABLE_FREQ)))
    {
        HAMLIB_TRACE;
        rig_set_vfo(rig, vfo_save);
    }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}


/* A bare letter needs a live receiver and satellite-mode observation.
 * Only a passive poll has already established that context. */
static bool receiver_relative_letter(const RIG *rig, vfo_t vfo)
{
    return (vfo == RIG_VFO_A || vfo == RIG_VFO_B)
           && rig_has_independent_main_sub_vfos(rig);
}

static freq_t compensate_frequency(const struct rig_state *rs, freq_t freq)
{
    return rs->vfo_comp == 0.0 ? freq :
           (freq_t)(freq / (1.0 + (double)rs->vfo_comp));
}

static int read_vfo_frequency(RIG *rig, vfo_t vfo, freq_t *freq,
                              bool *fresh, const char *func);
static void publish_frequency(RIG *rig, vfo_t vfo, freq_t *freq, int retcode);

/**
 * \brief get the frequency of the target VFO
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param freq  The location where to store the current frequency
 *
 *  Retrieves the frequency of the target VFO.
 *  The value stored at \a freq location equals RIG_FREQ_NONE when the current
 *  frequency of the VFO is not defined (e.g. blank memory).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_freq()
 */
#if BUILTINFUNC
#undef rig_get_freq
int HAMLIB_API rig_get_freq(RIG *rig, vfo_t vfo, freq_t *freq, const char *func)
{
    return read_vfo_frequency(rig, vfo, freq, NULL, func);
}
#define rig_get_freq(r,v,f) rig_get_freq(r,v,f,__builtin_FUNCTION())
#else
int HAMLIB_API rig_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    return read_vfo_frequency(rig, vfo, freq, NULL, NULL);
}
#endif

/* Polls defer publication of live fields until the routing check passes.
 * Cache hits already include compensation and must retain their age. */
static int read_vfo_frequency(RIG *rig, vfo_t vfo, freq_t *freq,
                              bool *fresh, const char *func)
{
    const struct rig_caps *caps;
    struct rig_state *rs;
    int retcode;
    vfo_t curr_vfo;
    rmode_t mode;
    pbwidth_t width;
    int cache_timeout_ms;
    bool use_cache;
    struct rig_cache_routing_snapshot routing;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    rs = STATE(rig);

    ENTERFUNC;
#if BUILTINFUNC
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, called from %s\n",
              __func__,
              rig_strvfo(vfo), func);
#else
    (void)func;
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s\n", __func__,
              rig_strvfo(vfo));
#endif

    ELAPSED1;

    if (!freq)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: freq ptr invalid\n", __func__);
        RETURNFUNC(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d) called vfo=%s\n", __func__, __LINE__,
              rig_strvfo(vfo));
    rig_cache_show(rig, __func__, __LINE__);


    retcode = refresh_k4_current_vfo(rig, &vfo);
    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    rig_get_cache_routing_snapshot(rig, &routing);
    curr_vfo = routing.current_vfo; // save vfo for restore later

    vfo = vfo_fixup_current(rig, vfo);

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d) vfo=%s, curr_vfo=%s\n", __FILE__, __LINE__,
              rig_strvfo(vfo), rig_strvfo(curr_vfo));

    /* morse_busy is a hint that the port may be busy - this reduces
     *   the chance that we get stalled on the api_mutex.
     *   But it still may happen(just not very often.)
     * It is copied to use_cache so the value is consistent throughout, and
     *   in case we ever need to add other conditions.
     */
    use_cache = morse_busy_load(rs);

    bool independent = rig_has_independent_main_sub_vfos(rig);

    if (vfo == RIG_VFO_CURR && !independent) { vfo = curr_vfo; }

    bool relative_letter = receiver_relative_letter(rig, vfo);

    if (use_cache && (relative_letter || (independent && vfo == RIG_VFO_TX)))
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    // we ignore get_freq for the uplink VFO for gpredict to behave better
    if ((rs->uplink == 1 && vfo == RIG_VFO_SUB)
            || (rs->uplink == 2 && vfo == RIG_VFO_MAIN)
            || (vfo == RIG_VFO_TX && routing.ptt == 0 && !independent)
            || use_cache)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: uplink=%d, ignoring get_freq\n", __func__,
                  rs->uplink);
        rig_debug(RIG_DEBUG_TRACE, "%s: split=%d, satmode=%d, tx_vfo=%s\n", __func__,
                  routing.split, routing.satmode,
                  rig_strvfo(routing.tx_vfo));
        // always return the cached freq for this clause
        int cache_ms_freq, cache_ms_mode, cache_ms_width;
        rig_get_cache(rig, vfo, freq, &cache_ms_freq, &mode, &cache_ms_mode, &width,
                      &cache_ms_width);
        ELAPSED2;
        if (independent && !*freq) { RETURNFUNC(-RIG_ENAVAIL); }
        RETURNFUNC(RIG_OK);
    }

    rig_cache_show(rig, __func__, __LINE__);
    LOCK(1);
    rig_get_cache_routing_snapshot(rig, &routing);

    rig_debug(RIG_DEBUG_CACHE, "%s: depth=%d\n", __func__,
              HAMLIB_DEPTH_LOAD(rig));

    // there are some rigs that can't get VFOA freq while VFOB is transmitting
    // so we'll return the cached VFOA freq for them
    // should we use the cached ptt maybe? No -- we have to be 100% sure we're in PTT to ignore this request
    if ((vfo == RIG_VFO_A || vfo == RIG_VFO_MAIN) && routing.split &&
            (rig->caps->rig_model == RIG_MODEL_FTDX101D
             || rig->caps->rig_model == RIG_MODEL_IC910))
    {
        // if we're in PTT don't get VFOA freq -- otherwise we interrupt transmission
        ptt_t ptt;
        HAMLIB_TRACE;
        retcode = rig_get_ptt(rig, RIG_VFO_CURR, &ptt);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        if (ptt)
        {
            rig_debug(RIG_DEBUG_TRACE,
                      "%s: split is on so returning VFOA last known freq\n",
                      __func__);
            rig_get_cache_freq(rig, RIG_VFO_A, freq, NULL);
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(RIG_OK);
        }
    }

    int cache_ms_freq, cache_ms_mode, cache_ms_width;
    rig_get_cache(rig, vfo, freq, &cache_ms_freq, &mode, &cache_ms_mode, &width,
                  &cache_ms_width);
    cache_timeout_ms = rig_get_cache_timeout_ms(rig, HAMLIB_CACHE_ALL);
    //rig_debug(RIG_DEBUG_TRACE, "%s: cache check1 age=%dms\n", __func__, cache_ms_freq);

    rig_cache_show(rig, __func__, __LINE__);

    // WSJT-X senses rig precision with 55 and 56 Hz values
    // We do not want to allow cache response with these values
    double last_two_digits = freq_last_two_digits(*freq);
    int wsjtx_special = last_two_digits == 55 || last_two_digits == 56;
    int rig_special = rig->caps->rig_model == RIG_MODEL_IC9100;

    if (!relative_letter
            && !(independent && vfo == RIG_VFO_TX) && !rig_special && !wsjtx_special
            && *freq != 0 && (cache_ms_freq < cache_timeout_ms
                                         || (cache_timeout_ms == HAMLIB_CACHE_ALWAYS
                                                 || rs->use_cached_freq)))
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s: %s cache hit age=%dms, freq=%.0f, use_cached_freq=%d\n", __func__,
                  rig_strvfo(vfo), cache_ms_freq, *freq, rs->use_cached_freq);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s: cache miss age=%dms, cached_vfo=%s, asked_vfo=%s, use_cached_freq=%d\n",
                  __func__,
                  cache_ms_freq,
                  rig_strvfo(vfo), rig_strvfo(vfo), rs->use_cached_freq);
    }

    caps = rig->caps;

    if (caps->get_freq == NULL)
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): vfo_opt=%d, model=%u\n", __func__,
              __LINE__, rs->vfo_opt, rig->caps->rig_model);

    // If we're in vfo_mode then rigctld will do any VFO swapping we need
    // If we detected doppler we skip the frequency check to make timing more consistent for relay control
    if ((caps->targetable_vfo & RIG_TARGETABLE_FREQ)
            || vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig)
            || (rs->vfo_opt == 1 && rig->caps->rig_model == RIG_MODEL_NETRIGCTL
                && rs->doppler == 0))
    {
        // If rig does not have set_vfo we need to change vfo
        if (vfo == RIG_VFO_CURR && caps->set_vfo == NULL && !independent)
        {
            vfo = vfo_fixup_current(rig, RIG_VFO_A);
            rig_debug(RIG_DEBUG_TRACE, "%s: no set_vfo so vfo=%s\n", __func__,
                      rig_strvfo(vfo));
        }

        retcode = caps->get_freq(rig, vfo, freq);

        rig_cache_show(rig, __func__, __LINE__);

        // sometimes a network rig like FLRig will return freq=0
        // so we'll just reuse the cache for that condition
        if (*freq == 0 && !independent)
        {
            int freq_ms, mode_ms, width_ms;
            rig_get_cache(rig, vfo, freq, &freq_ms, &mode, &mode_ms, &width, &width_ms);
        }

        if (retcode == RIG_OK && !independent)
        {
            rig_set_cache_freq(rig, vfo, *freq);
            rig_cache_show(rig, __func__, __LINE__);
        }
    }
    else
    {
        int rc2;

        if (rig->private_addr->passive_vfo_poll)
        {
            LOCK(0);
            RETURNFUNC(-RIG_ENTARGET);
        }

        // The ID-5100 cannot report its current A/B side, so an unknown side
        // cannot be restored after a targeted read.
        if (rig->caps->rig_model == RIG_MODEL_ID5100 &&
                (curr_vfo == RIG_VFO_CURR || curr_vfo == RIG_VFO_NONE))
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENTARGET);
        }

        if (!caps->set_vfo)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENAVAIL);
        }

        retcode = caps->set_vfo(rig, vfo);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        rig_cache_show(rig, __func__, __LINE__);

        HAMLIB_TRACE;
        retcode = caps->get_freq(rig, vfo, freq);
        /* try and revert even if we had an error above */
        rc2 = RIG_OK;

        if (curr_vfo != RIG_VFO_NONE)
        {
            rc2 = caps->set_vfo(rig, curr_vfo);
        }

        if (RIG_OK == retcode)
        {
            rig_cache_show(rig, __func__, __LINE__);
            if (!independent) { rig_set_cache_freq(rig, vfo, *freq); }
            rig_cache_show(rig, __func__, __LINE__);
            /* Return the first error code */
            retcode = rc2;
        }
    }

    if (rig->private_addr->passive_vfo_poll && retcode == -RIG_ENTARGET)
    {
        LOCK(0);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (independent && retcode != RIG_OK)
    {
        rig_set_cache_freq(rig, vfo, 0);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);
    }

    if (fresh) { *fresh = true; }
    else { publish_frequency(rig, vfo, freq, retcode); }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}

static void publish_frequency(RIG *rig, vfo_t vfo, freq_t *freq, int retcode)
{
    struct rig_state *rs = STATE(rig);
    struct rig_cache_routing_snapshot routing;
    bool independent = rig_has_independent_main_sub_vfos(rig);
    static int last_band = -1;
    int curr_band;

    *freq = compensate_frequency(rs, *freq);

    if (retcode == RIG_OK
            && (vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig)))
    {
        rs->current_freq = *freq;
    }

    if (rs->lo_freq != 0.0)
    {
        *freq += rs->lo_freq;
    }

    if (retcode == RIG_OK)
    {
        rig_cache_show(rig, __func__, __LINE__);
    }

    /* A live TX report does not identify the transmitting register. */
    if (!independent || vfo != RIG_VFO_TX) { rig_set_cache_freq(rig, vfo, *freq); }

    if (retcode == RIG_OK)
    {
        rig_cache_show(rig, __func__, __LINE__);
    }

    // we only want to look for band change on main vfo for now
    rig_get_cache_routing_snapshot(rig, &routing);

    if (*freq != 0 && (routing.current_vfo == RIG_VFO_A
                       || routing.current_vfo == RIG_VFO_MAIN))
    {
        curr_band = rig_get_band(rig, *freq, -1);

        if (routing.tx_vfo == vfo && curr_band != last_band)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: band changing to %s\n", __func__,
                      rig_get_band_str(rig, curr_band, 0));
            rig_band_changed(rig, curr_band);
            last_band = curr_band;
        }
    }

}

/**
 * \brief get the frequency of VFOA and VFOB
 * \param rig   The rig handle
 * \param freqA  The location where to store the VFOA/Main frequency
 * \param freqB  The location where to store the VFOB/Sub frequency
 *
 *  Retrieves the frequency of  VFOA/Main and VFOB/Sub
 *  The value stored at \a freq location equals RIG_FREQ_NONE when the current
 *  frequency of the VFO is not defined (e.g. blank memory).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_freq()
 */
// cppcheck-suppress unusedFunction
int HAMLIB_API rig_get_freqs(RIG *rig, freq_t *freqA, freq_t freqB)
{
    // we will attempt to avoid vfo swapping in this routine

    return (-RIG_ENIMPL);
}

static int mode_satisfies_request(rmode_t requested, rmode_t current)
{
    if (requested == current)
    {
        return 1;
    }

    if (requested == RIG_MODE_PKTUSB)
    {
        return current == RIG_MODE_USBD1 || current == RIG_MODE_USBD2
               || current == RIG_MODE_USBD3;
    }

    if (requested == RIG_MODE_PKTLSB)
    {
        return current == RIG_MODE_LSBD1 || current == RIG_MODE_LSBD2
               || current == RIG_MODE_LSBD3;
    }

    return 0;
}


/**
 * \brief set the mode of the target VFO
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param mode  The mode to set to
 * \param width The passband width to set to
 *
 * Sets the mode and associated passband of the target VFO.  The
 * passband \a width must be supported by the backend of the rig or
 * the special value RIG_PASSBAND_NOCHANGE which leaves the passband
 * unchanged from the current value or default for the mode determined
 * by the rig.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_mode()
 */
int HAMLIB_API rig_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    int retcode;
    int locked_mode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }

    ENTERFUNC;
    ELAPSED1;
    LOCK(1);
    retcode = refresh_k4_current_vfo(rig, &vfo);
    if (retcode != RIG_OK)
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s called, vfo=%s, mode=%s, width=%d, curr_vfo=%s\n", __func__,
              rig_strvfo(vfo), rig_strrmode(mode), (int)width,
              rig_strvfo(routing.current_vfo));

    rig_get_lock_mode(rig, &locked_mode);

    if (locked_mode)
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(RIG_OK);
    }

    // do not mess with mode while PTT is on
    if (routing.ptt)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s PTT on so set_mode ignored\n", __func__);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(RIG_OK);
    }

    caps = rig->caps;

    if (caps->set_mode == NULL)
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    bool independent = rig_has_independent_main_sub_vfos(rig);

    if (vfo == RIG_VFO_CURR && !independent)
    {
        vfo = routing.current_vfo;
    }

    if (independent && mode == RIG_MODE_NONE && morse_busy_load(STATE(rig)))
    {
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (!independent && mode == RIG_MODE_NONE)
    {
        pbwidth_t twidth;
        retcode = rig_get_mode(rig, vfo, &mode, &twidth);
    }

    vfo = vfo_fixup_current(rig, vfo);

    // Resolve a generic packet request against a specific DATA profile before setting it.
    /* Independent receivers resolve the mode within the target selection. */
    if (!independent && caps->get_mode && (width == RIG_PASSBAND_NOCHANGE
                           || mode == RIG_MODE_PKTUSB || mode == RIG_MODE_PKTLSB)
            && ((caps->targetable_vfo & RIG_TARGETABLE_MODE)
                || vfo == rig_get_current_vfo_state(rig)))
    {
        rmode_t mode_curr;
        pbwidth_t width_curr;
        retcode = caps->get_mode(rig, vfo, &mode_curr, &width_curr);

        if (retcode == RIG_OK && mode_satisfies_request(mode, mode_curr))
        {
            mode = mode_curr;

            if (width == RIG_PASSBAND_NOCHANGE)
            {
                rig_set_cache_mode(rig, vfo, mode_curr, width_curr);
                rig_debug(RIG_DEBUG_VERBOSE,
                          "%s: mode already %s and bw change not requested\n", __func__,
                          rig_strrmode(mode_curr));
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(RIG_OK);
            }
        }
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_MODE)
            || (independent && vfo == RIG_VFO_CURR)
            || vfo == rig_get_current_vfo_state(rig))
    {
        HAMLIB_TRACE;
        retcode = caps->set_mode(rig, vfo, mode, width);
        rig_debug(RIG_DEBUG_TRACE, "%s: targetable retcode after set_mode(%s)=%d\n",
                  __func__, rig_strrmode(mode), retcode);
    }
    else
    {
        int rc2;
        vfo_t curr_vfo;

        // If the rig does not support targetable mode, only set mode on an unselected if it is changing
        // to avoid unnecessary VFO swapping
        if (vfo != rig_get_current_vfo_state(rig))
        {
            freq_t cache_freq;
            rmode_t cache_mode;
            pbwidth_t cache_width;
            int cache_ms_freq, cache_ms_mode, cache_ms_width;

            rig_get_cache(rig, vfo, &cache_freq, &cache_ms_freq, &cache_mode,
                          &cache_ms_mode, &cache_width, &cache_ms_width);

            if (cache_mode == mode && width == RIG_PASSBAND_NOCHANGE)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: mode not changing, so ignoring\n",
                          __func__);
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(RIG_OK);
            }
        }

        rig_debug(RIG_DEBUG_TRACE, "%s: mode is not targetable, VFO swapping needed\n",
                  __func__);

        if (!caps->set_vfo)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENAVAIL);
        }

        curr_vfo = rig_get_current_vfo_state(rig);
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): curr_vfo=%s, vfo=%s\n", __func__,
                  __LINE__, rig_strvfo(curr_vfo), rig_strvfo(vfo));
        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, vfo);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        int skip_set_mode = 0;

        if (caps->get_mode && (width == RIG_PASSBAND_NOCHANGE
                               || mode == RIG_MODE_PKTUSB || mode == RIG_MODE_PKTLSB))
        {
            rmode_t mode_curr;
            pbwidth_t width_curr;

            retcode = caps->get_mode(rig, vfo, &mode_curr, &width_curr);

            if (retcode == RIG_OK && mode_satisfies_request(mode, mode_curr))
            {
                mode = mode_curr;

                if (width == RIG_PASSBAND_NOCHANGE)
                {
                    width = width_curr;
                    skip_set_mode = 1;
                }
            }
            else
            {
                retcode = RIG_OK;
            }
        }

        if (retcode == RIG_OK && !skip_set_mode)
        {
            retcode = caps->set_mode(rig, vfo, mode, width);
        }

        /* try and revert even if we had an error above */
        rc2 = caps->set_vfo(rig, curr_vfo);

        /* Return the first error code */
        if (retcode == RIG_OK)
        {
            retcode = rc2;
        }
    }

    if (retcode != RIG_OK)
    {
        if (independent) { rig_invalidate_cache_mode(rig, vfo); }

        rig_debug(RIG_DEBUG_TRACE, "%s: failed set_mode(%s)=%.23000s\n",
                  __func__, rig_strrmode(mode), rigerror(retcode));
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);
    }

    if (independent)
    {
        /* A preset or requested width is not a measurement in Hz. */
        rig_set_cache_mode(rig, vfo, mode, RIG_PASSBAND_NORMAL);
    }
    else if (caps->rig_model == RIG_MODEL_K3 || caps->rig_model == RIG_MODEL_K3S)
    {
        /* The radio can quantize a width or recall one with the new mode. */
        rig_invalidate_cache_mode(rig, vfo);
    }
    else
    {
        rig_set_cache_mode(rig, vfo, mode, width);
    }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}

static int read_vfo_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                         pbwidth_t *width, bool *fresh);
static void publish_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t *width);

/**
 * \brief get the mode of the target VFO
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param mode  The location where to store the current mode
 * \param width The location where to store the current passband width
 *
 *  Retrieves the mode and passband of the target VFO.
 *  If the backend is unable to determine the width, the \a width
 *  will be set to RIG_PASSBAND_NORMAL as a default.
 *  The value stored at \a mode location equals RIG_MODE_NONE when the current
 *  mode of the VFO is not defined (e.g. blank memory).
 *
 *  Note that if either \a mode or \a width is NULL, -RIG_EINVAL is returned.
 *  Both must be given even if only one is actually wanted.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_mode()
 */
int HAMLIB_API rig_get_mode(RIG *rig,
                            vfo_t vfo,
                            rmode_t *mode,
                            pbwidth_t *width)
{
    return read_vfo_mode(rig, vfo, mode, width, NULL);
}

static int read_vfo_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                         pbwidth_t *width, bool *fresh)
{
    const struct rig_caps *caps;
    struct rig_state *rs;
    int retcode;
    bool use_cache;
    int cache_timeout_ms;
    freq_t freq;
    vfo_t curr_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!mode || !width)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    rs = STATE(rig);

    if (caps->get_mode == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    retcode = refresh_k4_current_vfo(rig, &vfo);
    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    vfo = vfo_fixup_current(rig, vfo);

    bool independent = rig_has_independent_main_sub_vfos(rig);

    if (vfo == RIG_VFO_CURR && !independent) { vfo = curr_vfo; }

    *mode = RIG_MODE_NONE;
    rig_cache_show(rig, __func__, __LINE__);
    int cache_ms_freq, cache_ms_mode, cache_ms_width;
    rig_get_cache(rig, vfo, &freq, &cache_ms_freq, mode, &cache_ms_mode, width,
                  &cache_ms_width);
    cache_timeout_ms = rig_get_cache_timeout_ms(rig, HAMLIB_CACHE_ALL);
    rig_debug(RIG_DEBUG_TRACE, "%s: %s cache check age=%dms\n", __func__,
              rig_strvfo(vfo), cache_ms_mode);

    rig_cache_show(rig, __func__, __LINE__);

    // See comments in rig_get_freq
    use_cache = morse_busy_load(rs);

    bool complete = !independent || (*mode != RIG_MODE_NONE && *width > 0);
    bool cacheable = !receiver_relative_letter(rig, vfo);

    if (use_cache && (!cacheable || !complete))
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (cacheable && (cache_timeout_ms == HAMLIB_CACHE_ALWAYS || use_cache
            || rs->use_cached_mode) && complete)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache hit age mode=%dms, width=%dms\n",
                  __func__, cache_ms_mode, cache_ms_width);

        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (cacheable && (*mode != RIG_MODE_NONE && cache_ms_mode < cache_timeout_ms)
            && cache_ms_width < cache_timeout_ms)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache hit age mode=%dms, width=%dms\n",
                  __func__, cache_ms_mode, cache_ms_width);

        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache miss age mode=%dms, width=%dms\n",
                  __func__, cache_ms_mode, cache_ms_width);
    }

    LOCK(1); // we let the caching work before we lock things

    if (!rs->comm_state)
    {
        LOCK(0);
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_MODE)
            || vfo == RIG_VFO_CURR
            || vfo == rig_get_current_vfo_state(rig))
    {
        HAMLIB_TRACE;
        retcode = caps->get_mode(rig, vfo, mode, width);
        rig_debug(RIG_DEBUG_TRACE, "%s: retcode after get_mode=%d\n", __func__,
                  retcode);
        rig_cache_show(rig, __func__, __LINE__);
    }
    else
    {
        int rc2;

        if (rig->private_addr->passive_vfo_poll)
        {
            LOCK(0);
            RETURNFUNC(-RIG_ENTARGET);
        }

        if (!caps->set_vfo)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENAVAIL);
        }

        rig_debug(RIG_DEBUG_TRACE, "%s(%d): vfo=%s, curr_vfo=%s\n", __func__, __LINE__,
                  rig_strvfo(vfo), rig_strvfo(curr_vfo));
        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, vfo);

        rig_cache_show(rig, __func__, __LINE__);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        HAMLIB_TRACE;
        retcode = caps->get_mode(rig, vfo, mode, width);
        /* try and revert even if we had an error above */
        rc2 = caps->set_vfo(rig, curr_vfo);

        if (RIG_OK == retcode)
        {
            /* Return the first error code */
            retcode = rc2;
        }
    }

    if (retcode == RIG_OK)
    {
        if (fresh) { *fresh = true; }
        else { publish_mode(rig, vfo, *mode, width); }
    }
    else if (!(rig->private_addr->passive_vfo_poll && retcode == -RIG_ENTARGET))
    {
        rig_invalidate_cache_mode(rig, vfo);
    }
    rig_cache_show(rig, __func__, __LINE__);

    LOCK(0);
    ELAPSED2;
    RETURNFUNC(retcode);
}

static void publish_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t *width)
{
    if (vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig))
    {
        STATE(rig)->current_mode = mode;
        STATE(rig)->current_width = *width;
    }

    if (!rig_has_independent_main_sub_vfos(rig) && *width == RIG_PASSBAND_NORMAL
            && mode != RIG_MODE_NONE)
    {
        *width = rig_passband_normal(rig, mode);
    }

    rig_set_cache_mode(rig, vfo, mode, *width);
}

/**
 * \brief get the normal passband of a mode
 * \param rig   The rig handle
 * \param mode  The mode to get the passband
 *
 *  Returns the normal (default) passband for the given \a mode.
 *
 * \return the passband in Hz if the operation has been successful,
 * or a 0 if an error occurred (passband not found, whatever).
 *
 * \sa rig_passband_narrow(), rig_passband_wide()
 */
pbwidth_t HAMLIB_API rig_passband_normal(RIG *rig, rmode_t mode)
{
    const struct rig_state *rs;

    if (!rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return (RIG_PASSBAND_NORMAL);   /* huhu! */
    }

    ENTERFUNC;

    rs = STATE(rig);

    // return CW for CWR and RTTY for RTTYR
    if (mode == RIG_MODE_CWR) { mode = RIG_MODE_CW; }

    if (mode == RIG_MODE_RTTYR) { mode = RIG_MODE_RTTY; }

    for (int i = 0; i < HAMLIB_FLTLSTSIZ && rs->filters[i].modes; i++)
    {
        if (rs->filters[i].modes & mode)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: Return filter#%d, width=%d\n", __func__, i,
                      (int)rs->filters[i].width);
            RETURNFUNC(rs->filters[i].width);
        }
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: filter not found...returning %d\n", __func__,
              0);
    RETURNFUNC(0);
}


/**
 * \brief get the narrow passband of a mode
 * \param rig   The rig handle
 * \param mode  The mode to get the passband
 *
 *  Returns the narrow (closest) passband for the given \a mode.
 *  EXAMPLE: rig_set_mode(my_rig, RIG_MODE_LSB,
 *                          rig_passband_narrow(my_rig, RIG_MODE_LSB) );
 *
 * \return the passband in Hz if the operation has been successful,
 * or a 0 if an error occurred (passband not found, whatever).
 *
 * \sa rig_passband_normal(), rig_passband_wide()
 */
pbwidth_t HAMLIB_API rig_passband_narrow(RIG *rig, rmode_t mode)
{
    const struct rig_state *rs;
    pbwidth_t normal;

    if (!rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return (0);  /* huhu! */
    }

    ENTERFUNC;

    rs = STATE(rig);

    for (int i = 0; i < HAMLIB_FLTLSTSIZ - 1 && rs->filters[i].modes; i++)
    {
        if (rs->filters[i].modes & mode)
        {
            normal = rs->filters[i].width;

            for (i++; i < HAMLIB_FLTLSTSIZ && rs->filters[i].modes; i++)
            {
                if ((rs->filters[i].modes & mode) &&
                        (rs->filters[i].width < normal))
                {
                    RETURNFUNC(rs->filters[i].width);
                }
            }

            RETURNFUNC(0);
        }
    }

    RETURNFUNC(0);
}


/**
 * \brief get the wide passband of a mode
 * \param rig   The rig handle
 * \param mode  The mode to get the passband
 *
 *  Returns the wide (default) passband for the given \a mode.
 *  EXAMPLE: rig_set_mode(my_rig, RIG_MODE_AM,
 *                          rig_passband_wide(my_rig, RIG_MODE_AM) );
 *
 * \return the passband in Hz if the operation has been successful,
 * or a 0 if an error occurred (passband not found, whatever).
 *
 * \sa rig_passband_narrow(), rig_passband_normal()
 */
pbwidth_t HAMLIB_API rig_passband_wide(RIG *rig, rmode_t mode)
{
    const struct rig_state *rs;
    pbwidth_t normal;

    if (!rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return 0 ;   /* huhu! */
    }

    ENTERFUNC;

    rs = STATE(rig);

    for (int i = 0; i < HAMLIB_FLTLSTSIZ - 1 && rs->filters[i].modes; i++)
    {
        if (rs->filters[i].modes & mode)
        {
            normal = rs->filters[i].width;

            for (i++; i < HAMLIB_FLTLSTSIZ && rs->filters[i].modes; i++)
            {
                if ((rs->filters[i].modes & mode) &&
                        (rs->filters[i].width > normal))
                {
                    RETURNFUNC(rs->filters[i].width);
                }
            }

            RETURNFUNC(0);
        }
    }

    RETURNFUNC(0);
}


/**
 * \brief set the current VFO
 * \param rig   The rig handle
 * \param vfo   The VFO to set to
 *
 *  Sets the current VFO. The VFO can be RIG_VFO_A, RIG_VFO_B, RIG_VFO_C
 *  for VFOA, VFOB, VFOC respectively or RIG_VFO_MEM for Memory mode.
 *  Supported VFOs depends on rig capabilities.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_vfo()
 */
#if BUILTINFUNC
#undef rig_set_vfo
int HAMLIB_API rig_set_vfo(RIG *rig, vfo_t vfo, const char *func)
#define rig_set_vfo(r,v) rig_set_vfo(r,v,__builtin_FUNCTION())
#else
int HAMLIB_API rig_set_vfo(RIG *rig, vfo_t vfo)
#endif
{
    const struct rig_caps *caps;
    int retcode;
    freq_t curr_freq;
    vfo_t curr_vfo = RIG_VFO_CURR, tmp_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;
#if BUILTINFUNC
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, called from %s\n", __func__,
              rig_strvfo(vfo), func);
#else
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s\n", __func__, rig_strvfo(vfo));
#endif

    if (vfo == RIG_VFO_B || vfo == RIG_VFO_SUB)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s\n",
                  __func__, rig_strvfo(vfo));
    }

    vfo = vfo_fixup_current(rig, vfo);

    if (vfo == RIG_VFO_CURR)
    {
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (rig_has_get_vfo(rig))
    {
        retcode = rig_get_vfo(rig, &curr_vfo);

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: rig_get_vfo error=%.23000s\n", __func__,
                      rigerror(retcode));
        }

        if (retcode == RIG_OK && curr_vfo == vfo) { RETURNFUNC(RIG_OK); }
    }

    vfo = vfo_fixup_current(rig, vfo);

    caps = rig->caps;

    if (caps->set_vfo == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (twiddling(rig))
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: Ignoring set_vfo due to VFO twiddling\n",
                  __func__);
        ELAPSED2;
        RETURNFUNC(
            RIG_OK); // would be better as error but other software won't handle errors
    }

    LOCK(1);
    if (rig->private_addr->passive_vfo_poll)
    {
        LOCK(0);
        RETURNFUNC(-RIG_ENTARGET);
    }
    HAMLIB_TRACE;
    vfo_t vfo_save = rig_get_current_vfo_state(rig);

    bool independent = rig_has_independent_main_sub_vfos(rig);

    if (!independent && vfo != RIG_VFO_CURR) { rig_set_current_vfo_state(rig, vfo); }

    retcode = caps->set_vfo(rig, vfo);

    if (retcode == RIG_OK)
    {
        vfo = rig_get_current_vfo_state(rig); // vfo may change in the rig backend
        rig_observe_current_vfo(rig, vfo);
        rig_debug(RIG_DEBUG_TRACE, "%s: rs->current_vfo=%s\n", __func__,
                  rig_strvfo(vfo));
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: set_vfo %s failed with '%.10000s'\n", __func__,
                  rig_strvfo(vfo), rigerror(retcode));
        rig_set_current_vfo_state(rig, independent ? RIG_VFO_CURR : vfo_save);
    }

    // we need to update our internal freq to avoid getting detected as twiddling
    // we only get the freq if we set the vfo OK
    if (retcode == RIG_OK && caps->get_freq)
    {
        HAMLIB_TRACE;
        vfo_t probe = independent ? RIG_VFO_CURR : vfo;
        retcode = caps->get_freq(rig, probe, &curr_freq);
        rig_debug(RIG_DEBUG_TRACE, "%s: retcode from rig_get_freq = %d\n",
                  __func__,
                  retcode);

        if (retcode == RIG_OK || !independent)
        {
            rig_set_cache_freq(rig, probe, curr_freq);
        }
    }
    else
    {
        // if no get_freq clear all cache to be sure we refresh whatever we can
        rig_set_cache_freq(rig, RIG_VFO_ALL, (freq_t)0);
    }

    if (vfo != rig_get_current_vfo_state(rig) && rig_get_vfo(rig, &tmp_vfo) == -RIG_ENAVAIL)
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s: Expiring all cache due to VFO change and no get_vfo\n", __func__);
        // expire all cached items when we switch VFOs and get_vfo does not work
        rig_set_cache_freq(rig, RIG_VFO_ALL, 0);
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: returning %d, vfo=%s, curr_vfo=%s\n", __func__,
              retcode,
              rig_strvfo(vfo), rig_strvfo(rig_get_current_vfo_state(rig)));
    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}


/**
 * \brief get the current VFO
 * \param rig   The rig handle
 * \param vfo   The location where to store the current VFO
 *
 *  Retrieves the current VFO. The VFO can be RIG_VFO_A, RIG_VFO_B, RIG_VFO_C
 *  for VFOA, VFOB, VFOC respectively or RIG_VFO_MEM for Memory mode.
 *  Supported VFOs depends on rig capabilities.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_vfo()
 */
int HAMLIB_API rig_get_vfo(RIG *rig, vfo_t *vfo)
{
    struct rig_state *rs;
    int retcode = -RIG_EINTERNAL;
    int cache_ms;
    int cache_timeout_ms;
    bool use_cache;
    vfo_t result_vfo;

    if (CHECK_RIG_ARG(rig) || !vfo)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or *vfo is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;
    ELAPSED1;

    rs = STATE(rig);

//    if (caps->get_vfo == NULL && RIG_ICOM != RIG_BACKEND_NUM(rig->caps->rig_model))
    if (!rig_has_get_vfo(rig))
    {
        rig_debug(RIG_DEBUG_WARN, "%s: no get_vfo\n", __func__);
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    rig_get_cached_vfo(rig, &result_vfo, &cache_ms, &cache_timeout_ms);
    //rig_debug(RIG_DEBUG_TRACE, "%s: cache check age=%dms\n", __func__, cache_ms);

    // See comments in rig_get_freq
    use_cache = morse_busy_load(rs);

    if (rig_is_k4_family(rig) && result_vfo == RIG_VFO_NONE)
    {
        if (use_cache)
        {
            /* During Morse, derive the active side without issuing CAT or
             * publishing it as a fresh VFO observation. */
            struct rig_cache_routing_snapshot routing;
            rig_get_cache_routing_snapshot(rig, &routing);
            vfo_t active = routing.ptt ? routing.tx_vfo : RIG_VFO_A;
            bool pending = routing.ptt_pending;
            ELAPSED2;
            if (pending || (active != RIG_VFO_A && active != RIG_VFO_B))
            {
                RETURNFUNC(-RIG_ENAVAIL);
            }
            *vfo = active;
            RETURNFUNC(RIG_OK);
        }
    }
    else if (cache_ms < cache_timeout_ms || use_cache)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache hit age=%dms, vfo=%s\n", __func__,
                  cache_ms, rig_strvfo(result_vfo));
        *vfo = result_vfo;
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache miss age=%dms\n", __func__, cache_ms);
    }

    HAMLIB_TRACE;
    LOCK(1);

    if (!rig_has_get_vfo(rig))
    {
        // The refusal came in while this caller waited for the lock
        retcode = -RIG_ENAVAIL;
    }
    else
    {
        retcode = rig->caps->get_vfo(rig, &result_vfo);

        if (retcode == RIG_OK)
        {
            rig_observe_current_vfo(rig, result_vfo);
            *vfo = result_vfo;
        }
        else if (retcode == -RIG_ENAVAIL
                 && RIG_ICOM == RIG_BACKEND_NUM(rig->caps->rig_model))
        {
            /* icom_get_vfo() found the rig lacks 07 D2; a refusal in standby
               or a timeout goes to the caller.  rig_caps is one static per
               model, shared by every rig opened from it, so remember this
               on the handle */
            no_get_vfo_set(rig);
            *vfo = RIG_VFO_A;
            LOCK(0);
            RETURNFUNC(RIG_OK);
        }
    }

    if (retcode != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: returning %d(%.10000s)\n", __func__, retcode,
                  rigerror(retcode));
    }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}


/**
 * \brief set PTT on/off
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ptt   The PTT status to set to
 *
 *  Sets "Push-To-Talk" on/off.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_ptt()
 */
int HAMLIB_API rig_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    const struct rig_caps *caps;
    struct rig_state *rs;
    hamlib_port_t *rp, *pttp;
    int retcode = RIG_OK;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    caps = rig->caps;
    rs = STATE(rig);
    rp = RIGPORT(rig);
    pttp = PTTPORT(rig);

    LOCK(1);

    switch (pttp->type.ptt)
    {
    case RIG_PTT_RIG:
        if (ptt == RIG_PTT_ON_MIC || ptt == RIG_PTT_ON_DATA)
        {
            ptt = RIG_PTT_ON;
        }
        HL_FALLTHROUGH

    case RIG_PTT_RIG_MICDATA:
        if (caps->set_ptt == NULL)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENIMPL);
        }

        if ((caps->targetable_vfo & RIG_TARGETABLE_PTT)
                || vfo == RIG_VFO_CURR
                || vfo == rig_get_current_vfo_state(rig))
        {
            int retry = 3;
            ptt_t tptt;

            do
            {
                HAMLIB_TRACE;
                retcode = caps->set_ptt(rig, vfo, ptt);

                if (retcode != RIG_OK)
                {
                    ELAPSED2;
                    LOCK(0);
                    RETURNFUNC(retcode);
                }

#if 0
                hl_usleep(50 * 1000); // give PTT a chance to do its thing

                // don't use the cached value and check to see if it worked
                rig_invalidate_cache_ptt(rig);

                tptt = -1;
                // IC-9700 is failing on get_ptt right after set_ptt in split mode
                retcode = rig_get_ptt(rig, vfo, &tptt);

                if (retcode != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_ERR, "%s: rig_get_ptt failed: %s\b", __func__,
                              rigerror(retcode));
                    retcode = RIG_OK; // fake the retcode so we retry
                }

                if (tptt != ptt) { rig_debug(RIG_DEBUG_WARN, "%s: failed, retry=%d\n", __func__, retry); }

#else
                tptt = ptt;
#endif
            }
            while (tptt != ptt && retry-- > 0 && retcode == RIG_OK);
        }
        else
        {
            vfo_t curr_vfo;
            int backend_num;
            int targetable_ptt;

            if (!caps->set_vfo)
            {
                LOCK(0);
                ELAPSED2;
                RETURNFUNC(-RIG_ENAVAIL);
            }

            curr_vfo = rig_get_current_vfo_state(rig);
            HAMLIB_TRACE;
            backend_num = RIG_BACKEND_NUM(rig->caps->rig_model);

            switch (backend_num)
            {
            // most rigs have only one PTT VFO so we can set that flag here
            case RIG_ICOM:
            case RIG_KENWOOD:
            case RIG_YAESU:
                targetable_ptt = 1;
            }


            if (!targetable_ptt)
            {
                retcode = caps->set_vfo(rig, vfo);
            }

            if (retcode == RIG_OK)
            {
                int rc2;
                int retry = 3;
                ptt_t tptt;

                do
                {
                    HAMLIB_TRACE;
                    retcode = caps->set_ptt(rig, vfo, ptt);

                    if (retcode != RIG_OK)
                    {
                        ELAPSED2;
                        LOCK(0);
                        RETURNFUNC(retcode);
                    }

#if 0
                    retcode = rig_get_ptt(rig, vfo, &tptt);

                    if (tptt != ptt) { rig_debug(RIG_DEBUG_WARN, "%s: failed, retry=%d\n", __func__, retry); }

#else
                    tptt = ptt;
#endif
                }
                while (tptt != ptt && retry-- > 0 && retcode == RIG_OK);

                /* try and revert even if we had an error above */
                HAMLIB_TRACE;

                rc2 = RIG_OK;

                if (!targetable_ptt)
                {
                    rc2 = caps->set_vfo(rig, curr_vfo);
                }

                /* Return the first error code */
                if (RIG_OK == retcode)
                {
                    retcode = rc2;
                }
            }
        }

        break;

    case RIG_PTT_SERIAL_DTR:

        /* when the PTT port is not the control port we want to free the
           port when PTT is reset and seize the port when PTT is set,
           this allows limited sharing of the PTT port between
           applications so long as there is no contention */
        if (strcmp(pttp->pathname, rp->pathname)
                && pttp->fd < 0
                && RIG_PTT_OFF != ptt)
        {

            pttp->fd = ser_open(pttp);

            if (pttp->fd < 0)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: cannot open PTT device \"%s\"\n",
                          __func__,
                          pttp->pathname);
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(-RIG_EIO);
            }

            /* Needed on Linux because the serial port driver sets RTS/DTR
               high on open - set both since we offer no control of
               the non-PTT line and low is better than high */
            retcode = ser_set_rts(pttp, 0);

            if (RIG_OK != retcode)
            {
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(retcode);
            }
        }

        retcode = ser_set_dtr(pttp, ptt != RIG_PTT_OFF);

        rig_debug(RIG_DEBUG_TRACE, "%s:  rigport=%s, pttport=%s, ptt_share=%d\n",
                  __func__, rp->pathname, pttp->pathname, rs->ptt_share);

        if (strcmp(pttp->pathname, rp->pathname)
                && ptt == RIG_PTT_OFF && rs->ptt_share != 0)
        {
            /* free the port */
            ser_close(pttp);
        }

        break;

    case RIG_PTT_SERIAL_RTS:

        /* when the PTT port is not the control port we want to free the
           port when PTT is reset and seize the port when PTT is set,
           this allows limited sharing of the PTT port between
           applications so long as there is no contention */
        if (strcmp(pttp->pathname, rp->pathname)
                && pttp->fd < 0
                && RIG_PTT_OFF != ptt)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: PTT RTS debug#1\n", __func__);

            pttp->fd = ser_open(pttp);

            if (pttp->fd < 0)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: cannot open PTT device \"%s\"\n",
                          __func__,
                          pttp->pathname);
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(-RIG_EIO);
            }

            /* Needed on Linux because the serial port driver sets RTS/DTR
               high on open - set both since we offer no control of the
               non-PTT line and low is better than high */
            retcode = ser_set_dtr(pttp, 0);

            if (RIG_OK != retcode)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: ser_set_dtr retcode=%d\n", __func__, retcode);
                ELAPSED2;
                LOCK(0);
                RETURNFUNC(retcode);
            }
        }

        retcode = ser_set_rts(pttp, ptt != RIG_PTT_OFF);

        rig_debug(RIG_DEBUG_TRACE, "%s:  rigport=%s, pttport=%s, ptt_share=%d\n",
                  __func__, rp->pathname, pttp->pathname, rs->ptt_share);

        if (strcmp(pttp->pathname, rp->pathname)
                && ptt == RIG_PTT_OFF && rs->ptt_share != 0)
        {
            /* free the port */
            ser_close(pttp);
        }

        break;

    case RIG_PTT_PARALLEL:
        retcode = par_ptt_set(pttp, ptt);
        break;

    case RIG_PTT_CM108:
        retcode = cm108_ptt_set(pttp, ptt);
        break;

    case RIG_PTT_GPIO:
    case RIG_PTT_GPION:
        retcode = gpio_ptt_set(pttp, ptt);
        break;

    case RIG_PTT_NONE:
        // allowed for use with VOX and WSJT-X
        break;

    default:
        rig_debug(RIG_DEBUG_WARN, "%s: unknown PTT type=%d\n", __func__,
                  pttp->type.ptt);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_EINVAL);
    }

    if (RIG_OK == retcode)
    {
        rs->transmit = ptt != RIG_PTT_OFF;
    }

    // some rigs like the FT-2000 with the SCU-17 need just a bit of time to let the relays work
    // can affect fake it mode in WSJT-X when the rig is still in transmit and freq change
    // is requested on a rig that can't change freq on a transmitting VFO
    if (ptt != RIG_PTT_ON) { hl_usleep(50 * 1000); }

    rig_set_cache_ptt(rig, ptt);

    if (retcode != RIG_OK) { rig_debug(RIG_DEBUG_ERR, "%s: Return code=%d\n", __func__, retcode); }

    if (rs->post_ptt_delay > 0) { hl_usleep(rs->post_ptt_delay * 1000); }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(retcode);
}


/**
 * \brief get the status of the PTT
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ptt   The location where to store the status of the PTT
 *
 *  Retrieves the status of PTT (are we on the air?).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_ptt()
 */
int HAMLIB_API rig_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    const struct rig_caps *caps;
    struct rig_state *rs;
    hamlib_port_t *rp, *pttp;
    int retcode = RIG_OK;
    int status;
    vfo_t curr_vfo;
    int cache_ms;
    int cache_timeout_ms;
    int targetable_ptt = 0;
    int backend_num;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    rs = STATE(rig);
    rp = RIGPORT(rig);
    pttp = PTTPORT(rig);

    ELAPSED1;
    ENTERFUNC;

    if (!ptt)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    ptt_t cached_ptt;
    rig_get_cache_ptt(rig, &cached_ptt, &cache_ms, &cache_timeout_ms);
    rig_debug(RIG_DEBUG_TRACE, "%s: cache check age=%dms\n", __func__, cache_ms);

    if (cache_ms < cache_timeout_ms)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache hit age=%dms\n", __func__, cache_ms);
        *ptt = cached_ptt;
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache miss age=%dms\n", __func__, cache_ms);
    }

    caps = rig->caps;

    LOCK(1);

    switch (pttp->type.ptt)
    {
    case RIG_PTT_RIG:
    case RIG_PTT_RIG_MICDATA:
        if (!caps->get_ptt)
        {
            *ptt = rs->transmit ? RIG_PTT_ON : RIG_PTT_OFF;
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(RIG_OK);
        }

        if ((caps->targetable_vfo & RIG_TARGETABLE_PTT)
                || vfo == RIG_VFO_CURR
                || vfo == rig_get_current_vfo_state(rig))
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        if (!caps->set_vfo)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(-RIG_ENAVAIL);
        }

        curr_vfo = rig_get_current_vfo_state(rig);
        HAMLIB_TRACE;
        backend_num = RIG_BACKEND_NUM(rig->caps->rig_model);

        switch (backend_num)
        {
        // most rigs have only one PTT VFO so we can set that flag here
        case 0:
        case RIG_ICOM:
        case RIG_KENWOOD:
        case RIG_YAESU:
            targetable_ptt = 1;
        }

        if (!targetable_ptt)
        {
            retcode = caps->set_vfo(rig, vfo);
        }

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        HAMLIB_TRACE;
        retcode = caps->get_ptt(rig, vfo, ptt);

        /* try and revert even if we had an error above */
        if (!targetable_ptt)
        {
            int rc2 = caps->set_vfo(rig, curr_vfo);

            if (RIG_OK == retcode)
            {
                /* Return the first error code */
                retcode = rc2;
                rig_set_cache_ptt(rig, *ptt);
            }
        }

        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_SERIAL_RTS:
#if 0 // do not use caps->get_ptt https://github.com/Hamlib/Hamlib/issues/1241
        if (caps->get_ptt)
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            LOCK(0);
            ELAPSED2;
            RETURNFUNC(retcode);
        }

#endif

        if (strcmp(pttp->pathname, rp->pathname)
                && pttp->fd < 0)
        {
            /* port is closed so assume PTT off */
            *ptt = RIG_PTT_OFF;
        }
        else
        {
            retcode = ser_get_rts(pttp, &status);
            *ptt = status ? RIG_PTT_ON : RIG_PTT_OFF;
        }

        rig_set_cache_ptt(rig, *ptt);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_SERIAL_DTR:
#if 0 // do not use caps->get_ptt https://github.com/Hamlib/Hamlib/issues/1241
        if (caps->get_ptt)
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

#endif

        if (strcmp(pttp->pathname, rp->pathname)
                && pttp->fd < 0)
        {
            /* port is closed so assume PTT off */
            *ptt = RIG_PTT_OFF;
        }
        else
        {
            retcode = ser_get_dtr(pttp, &status);
            *ptt = status ? RIG_PTT_ON : RIG_PTT_OFF;
        }

        rig_set_cache_ptt(rig, *ptt);
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_PARALLEL:
        if (caps->get_ptt)
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        retcode = par_ptt_get(pttp, ptt);

        if (retcode == RIG_OK)
        {
            rig_set_cache_ptt(rig, *ptt);
        }

        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_CM108:
        if (caps->get_ptt)
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        retcode = cm108_ptt_get(pttp, ptt);

        if (retcode == RIG_OK)
        {
            rig_set_cache_ptt(rig, *ptt);
        }

        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_GPIO:
    case RIG_PTT_GPION:
        if (caps->get_ptt)
        {
            HAMLIB_TRACE;
            retcode = caps->get_ptt(rig, vfo, ptt);

            if (retcode == RIG_OK)
            {
                rig_set_cache_ptt(rig, *ptt);
            }

            ELAPSED2;
            LOCK(0);
            RETURNFUNC(retcode);
        }

        retcode = gpio_ptt_get(pttp, ptt);

        if (retcode == RIG_OK)
        {
            rig_set_cache_ptt(rig, *ptt);
        }

        ELAPSED2;
        LOCK(0);
        RETURNFUNC(retcode);

    case RIG_PTT_NONE:
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);    /* not available */

    default:
        ELAPSED2;
        LOCK(0);
        RETURNFUNC(-RIG_EINVAL);
    }

    ELAPSED2;
    LOCK(0);
    RETURNFUNC(RIG_OK);
}


/**
 * \brief get the status of the DCD
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param dcd   The location where to store the status of the DCD
 *
 *  Retrieves the status of DCD (is squelch open?).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd)
{
    const struct rig_caps *caps;
    hamlib_port_t *dcdp;
    int retcode, status;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!dcd)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    dcdp = DCDPORT(rig);

    switch (dcdp->type.dcd)
    {
    case RIG_DCD_RIG:
        if (caps->get_dcd == NULL)
        {
            ELAPSED2;
            RETURNFUNC(-RIG_ENIMPL);
        }

        if (rig_vfo_is_current(rig, vfo))
        {
            HAMLIB_TRACE;
            retcode = caps->get_dcd(rig, vfo, dcd);
            ELAPSED2;
            RETURNFUNC(retcode);
        }

        retcode = prepare_vfo(rig, vfo, &scope);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            RETURNFUNC(retcode);
        }

        HAMLIB_TRACE;
        retcode = caps->get_dcd(rig, vfo, dcd);
        retcode = finish_vfo(rig, &scope, retcode);

        ELAPSED2;
        RETURNFUNC(retcode);

        break;

    case RIG_DCD_SERIAL_CTS:
        retcode = ser_get_cts(dcdp, &status);
        *dcd = status ? RIG_DCD_ON : RIG_DCD_OFF;
        ELAPSED2;
        RETURNFUNC(retcode);

    case RIG_DCD_SERIAL_DSR:
        retcode = ser_get_dsr(dcdp, &status);
        *dcd = status ? RIG_DCD_ON : RIG_DCD_OFF;
        ELAPSED2;
        RETURNFUNC(retcode);

    case RIG_DCD_SERIAL_CAR:
        retcode = ser_get_car(dcdp, &status);
        *dcd = status ? RIG_DCD_ON : RIG_DCD_OFF;
        ELAPSED2;
        RETURNFUNC(retcode);


    case RIG_DCD_PARALLEL:
        retcode = par_dcd_get(dcdp, dcd);
        ELAPSED2;
        RETURNFUNC(retcode);

    case RIG_DCD_GPIO:
    case RIG_DCD_GPION:
        retcode = gpio_dcd_get(dcdp, dcd);
        ELAPSED2;
        RETURNFUNC(retcode);

    case RIG_DCD_NONE:
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);    /* not available */

    default:
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    ELAPSED2;
    RETURNFUNC(RIG_OK);
}


/**
 * \brief set the repeater shift
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rptr_shift    The repeater shift to set to
 *
 *  Sets the current repeater shift.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_rptr_shift()
 */
int HAMLIB_API rig_set_rptr_shift(RIG *rig, vfo_t vfo, rptr_shift_t rptr_shift)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_rptr_shift == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_rptr_shift(rig, vfo, rptr_shift);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->set_rptr_shift(rig, vfo, rptr_shift);
    retcode = finish_vfo(rig, &scope, retcode);

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief get the current repeater shift
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rptr_shift    The location where to store the current repeater shift
 *
 *  Retrieves the current repeater shift.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_rptr_shift()
 */
int HAMLIB_API rig_get_rptr_shift(RIG *rig, vfo_t vfo, rptr_shift_t *rptr_shift)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!rptr_shift)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_rptr_shift == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_rptr_shift(rig, vfo, rptr_shift);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode =  caps->get_rptr_shift(rig, vfo, rptr_shift);
    retcode = finish_vfo(rig, &scope, retcode);

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief set the repeater offset
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rptr_offs The VFO to set to
 *
 *  Sets the current repeater offset.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_rptr_offs()
 */
int HAMLIB_API rig_set_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t rptr_offs)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_rptr_offs == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_rptr_offs(rig, vfo, rptr_offs);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = caps->set_rptr_offs(rig, vfo, rptr_offs);
    retcode = finish_vfo(rig, &scope, retcode);

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief get the current repeater offset
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rptr_offs The location where to store the current repeater offset
 *
 *  Retrieves the current repeater offset.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_rptr_offs()
 */
int HAMLIB_API rig_get_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t *rptr_offs)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!rptr_offs)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_rptr_offs == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_rptr_offs(rig, vfo, rptr_offs);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = caps->get_rptr_offs(rig, vfo, rptr_offs);
    retcode = finish_vfo(rig, &scope, retcode);

    ELAPSED2;
    RETURNFUNC(retcode);
}


static bool rig_has_fixed_k3_split(const struct rig_caps *caps)
{
    return caps->rig_model == RIG_MODEL_K3 || caps->rig_model == RIG_MODEL_K3S;
}

/**
 * \brief set the split frequencies
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_freq   The transmit split frequency to set to
 *
 *  Sets the split(TX) frequency.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_split_freq(), rig_set_split_vfo()
 */
int HAMLIB_API rig_set_split_freq(RIG *rig, vfo_t vfo, freq_t tx_freq)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    int retcode, rc2;
    vfo_t curr_vfo, tx_vfo;
    freq_t tfreq = 0;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }

    ENTERFUNC2;
    ELAPSED1;

    caps = rig->caps;

    if (rig_has_independent_main_sub_vfos(rig) && caps->set_split_freq)
    {
        LOCK(1);
        retcode = caps->set_split_freq(rig, vfo, tx_freq);
        LOCK(0);
        RETURNFUNC2(retcode);
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, curr_vfo=%s, tx_freq=%.0f\n",
              __func__,
              rig_strvfo(vfo), rig_strvfo(routing.current_vfo), tx_freq);

    if (rig_has_fixed_k3_split(caps) && caps->set_split_freq_mode
            && routing.ptt == RIG_PTT_OFF)
    {
        retcode = caps->set_split_freq_mode(rig, RIG_VFO_B, tx_freq,
                                             RIG_MODE_NONE, RIG_PASSBAND_NOCHANGE);
        ELAPSED2;
        RETURNFUNC2(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Turn split on if not enabled already
        retcode = rig_set_split_vfo(rig, routing.current_vfo, RIG_SPLIT_ON, vfo_fixup(rig,
                                    RIG_VFO_OTHER, RIG_SPLIT_OFF));

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error turning split on: result=%d\n", __func__,
                      retcode);
            ELAPSED2;
            RETURNFUNC2(retcode);
        }
    }

    // TX VFO may change after enabling split
    rig_get_cache_routing_snapshot(rig, &routing);
    tx_vfo = routing.tx_vfo;

    // While transmitting, setting the TX frequency again can drop PTT on the
    // band check in rig_set_freq() or stall on rigs that refuse it during TX
    if (routing.ptt != RIG_PTT_OFF
            && rig_get_freq(rig, tx_vfo, &tfreq) == RIG_OK
            && tfreq == tx_freq)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: TX freq already set while transmitting\n",
                  __func__);
        ELAPSED2;
        RETURNFUNC2(RIG_OK);
    }

    // Use set_split_freq directly if implemented and frequency is targetable
    if (caps->set_split_freq && (caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        HAMLIB_TRACE;
        retcode = caps->set_split_freq(rig, tx_vfo, tx_freq);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_freq(rig, tx_vfo, tx_freq);
        }

        RETURNFUNC2(retcode);
    }

    // Alternatively, use set_freq if frequency is targetable
    if (caps->set_freq && (caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        int retry = 3;

        do
        {
            HAMLIB_TRACE;
            retcode = rig_set_freq(rig, tx_vfo, tx_freq);

            if (retcode != RIG_OK)
            {
                RETURNFUNC2(retcode);
            }

#if 0 // this verification seems to be causing bad behavior on some rigs
            retcode = rig_get_freq(rig, tx_vfo, &tfreq);
#else
            tfreq = tx_freq;
#endif
        }
        while (tfreq != tx_freq && retry-- > 0 && retcode == RIG_OK);

        ELAPSED2;
        RETURNFUNC2(retcode);
    }

    // Assisted mode: Swap VFOs and try either set_split_freq or set_freq
    curr_vfo = routing.current_vfo;
    vfo = vfo_fixup_current(rig, vfo);

    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, tx_vfo);
    }
    else if (rig_has_vfo_op(rig, RIG_OP_TOGGLE) && caps->vfo_op)
    {
        retcode = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }
    else
    {
        ELAPSED2;
        RETURNFUNC2(-RIG_ENAVAIL);
    }

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC2(retcode);
    }

    int retry = 3;

    do
    {
        // doing get_freq seems to break on some rigs that can't read freq immediately after set
        if (caps->set_split_freq)
        {
            HAMLIB_TRACE;
            retcode = caps->set_split_freq(rig, vfo, tx_freq);
        }
        else
        {
            HAMLIB_TRACE;
            retcode = rig_set_freq(rig, RIG_VFO_CURR, tx_freq);
        }

        tfreq = tx_freq;
    }
    while (tfreq != tx_freq && retry-- > 0 && retcode == RIG_OK);

    if (retcode == RIG_OK)
    {
        rig_set_cache_freq(rig, tx_vfo, tx_freq);
    }

    /* try and revert even if we had an error above */
    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        rc2 = RIG_OK;

        if (!(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
        {
            rc2 = caps->set_vfo(rig, curr_vfo);
        }
    }
    else
    {
        rc2 = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    ELAPSED2;
    RETURNFUNC2(retcode);
}


static bool rig_has_k3_split_readback(const RIG *rig)
{
    return rig->caps->rig_model == RIG_MODEL_K3
           || rig->caps->rig_model == RIG_MODEL_K3S;
}

static int rig_get_split_read_routing(
    RIG *rig, vfo_t vfo, struct rig_cache_routing_snapshot *routing)
{
    rig_get_cache_routing_snapshot(rig, routing);

    if (rig_has_k3_split_readback(rig) || rig_has_independent_main_sub_vfos(rig))
    {
        return rig_get_split_vfo(rig, vfo, &routing->split, &routing->tx_vfo);
    }

    return RIG_OK;
}


/**
 * \brief get the current split frequencies
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_freq   The location where to store the current transmit split frequency
 *
 *  Retrieves the current split(TX) frequency.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_split_freq()
 */
int HAMLIB_API rig_get_split_freq(RIG *rig, vfo_t vfo, freq_t *tx_freq)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    int retcode = -RIG_EPROTO, rc2;
    vfo_t tx_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!tx_freq)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    retcode = rig_get_split_read_routing(rig, vfo, &routing);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Split frequency not available if split is off
        *tx_freq = 0;
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    // Use get_split_freq directly if implemented and frequency is targetable
    if (caps->get_split_freq && (caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        HAMLIB_TRACE;

        if (rig_has_independent_main_sub_vfos(rig))
        {
            LOCK(1);
            retcode = caps->get_split_freq(rig, tx_vfo, tx_freq);
            LOCK(0);
            RETURNFUNC(retcode);
        }

        retcode = caps->get_split_freq(rig, tx_vfo, tx_freq);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_freq(rig, tx_vfo, *tx_freq);
        }

        RETURNFUNC(retcode);
    }

    // Alternatively, use get_freq if frequency is targetable
    if (caps->get_freq && (caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        HAMLIB_TRACE;
        retcode = caps->get_freq(rig, tx_vfo, tx_freq);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_freq(rig, tx_vfo, *tx_freq);
        }

        RETURNFUNC(retcode);
    }

    // Assisted mode: Swap VFOs and try either get_split_freq or get_freq
    vfo = vfo_fixup_current(rig, vfo);

    if (caps->set_vfo)
    {
        // if the underlying rig has OP_XCHG we don't need to set VFO
        if (!rig_has_vfo_op(rig, RIG_OP_XCHG)
                && !(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
        {
            HAMLIB_TRACE;
            retcode = caps->set_vfo(rig, tx_vfo);

            if (retcode != RIG_OK) { RETURNFUNC(retcode); }
        }

        retcode = RIG_OK;
    }
    else if (rig_has_vfo_op(rig, RIG_OP_TOGGLE) && caps->vfo_op)
    {
        retcode = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }
    else
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (caps->get_split_freq)
    {
        HAMLIB_TRACE;
        retcode = caps->get_split_freq(rig, vfo, tx_freq);
    }
    else
    {
        HAMLIB_TRACE;
        retcode = caps->get_freq ? caps->get_freq(rig, RIG_VFO_CURR,
                  tx_freq) : -RIG_ENIMPL;
    }

    if (retcode == RIG_OK)
    {
        rig_set_cache_freq(rig, tx_vfo, *tx_freq);
    }

    /* try and revert even if we had an error above */
    if (caps->set_vfo)
    {
        vfo_t save_vfo;
        // If we started with RIG_VFO_CURR we need to choose VFO_A/MAIN as appropriate to return to
        //rig_debug(RIG_DEBUG_TRACE, "%s: save_vfo=%s, hasmainsub=%d\n",__func__, rig_strvfo(save_vfo), VFO_HAS_MAIN_SUB);
        save_vfo = VFO_HAS_MAIN_SUB ? RIG_VFO_MAIN : RIG_VFO_A;

        rig_debug(RIG_DEBUG_TRACE, "%s: restoring vfo=%s\n", __func__,
                  rig_strvfo(save_vfo));
        HAMLIB_TRACE;

        if (!rig_has_vfo_op(rig, RIG_OP_XCHG)
                && !(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
        {
            rc2 = caps->set_vfo(rig, save_vfo);
        }
        else
        {
            rc2 = RIG_OK;
        }
    }
    else
    {
        rc2 = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: tx_freq=%.0f\n", __func__, *tx_freq);

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief set the split modes
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_mode   The transmit split mode to set to
 * \param tx_width The transmit split width to set to or the special
 * value RIG_PASSBAND_NOCHANGE which leaves the passband unchanged
 * from the current value or default for the mode determined by the
 * rig.
 *
 *  Sets the split(TX) mode. On the Elecraft K4, this sets VFO B's mode
 *  without changing the split enable state.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_split_mode()
 */
int HAMLIB_API rig_set_split_mode(RIG *rig,
                                  vfo_t vfo,
                                  rmode_t tx_mode,
                                  pbwidth_t tx_width)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    int retcode, rc2;
    vfo_t curr_vfo, tx_vfo, rx_vfo;
    freq_t cache_freq;
    rmode_t cache_mode;
    pbwidth_t cache_width;
    int cache_ms_freq, cache_ms_mode, cache_ms_width;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }

    ELAPSED1;
    ENTERFUNC;

    caps = rig->caps;

    if (rig_has_independent_main_sub_vfos(rig) && caps->set_split_mode)
    {
        LOCK(1);
        retcode = caps->set_split_mode(rig, vfo, tx_mode, tx_width);
        LOCK(0);
        RETURNFUNC(retcode);
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    if (rig_is_k4_family(rig) && caps->set_split_mode)
    {
        retcode = routing.ptt ? RIG_OK
                  : caps->set_split_mode(rig, RIG_VFO_B, tx_mode, tx_width);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (rig_has_fixed_k3_split(caps) && caps->set_split_mode
            && routing.ptt == RIG_PTT_OFF)
    {
        if (tx_mode == RIG_MODE_NONE)
        {
            retcode = caps->get_split_mode(rig, RIG_VFO_B, &tx_mode, &cache_width);

            if (retcode != RIG_OK) { RETURNFUNC(retcode); }
        }

        retcode = caps->set_split_mode(rig, RIG_VFO_B, tx_mode, tx_width);

        if (retcode == RIG_OK)
        {
            retcode = rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);
        }

        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Turn split on if not enabled already
        retcode = rig_set_split_vfo(rig, routing.current_vfo, RIG_SPLIT_ON, vfo_fixup(rig,
                                    RIG_VFO_OTHER, RIG_SPLIT_OFF));

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error turning split on: result=%d\n", __func__,
                      retcode);
            ELAPSED2;
            RETURNFUNC(retcode);
        }
    }

    // TX VFO may change after enabling split
    rig_get_cache_routing_snapshot(rig, &routing);
    tx_vfo = routing.tx_vfo;

    // do not mess with mode while PTT is on
    if (routing.ptt)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s PTT on so set_split_mode ignored\n", __func__);
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (tx_mode == RIG_MODE_NONE)
    {
        // Get TX VFO mode from cache to avoid extra VFO swapping
        rig_get_cache(rig, tx_vfo, &cache_freq, &cache_ms_freq, &cache_mode,
                      &cache_ms_mode, &cache_width, &cache_ms_width);
        tx_mode = cache_mode;
    }

    // Use set_split_mode directly if implemented and mode is targetable
    if (caps->set_split_mode && (caps->targetable_vfo & RIG_TARGETABLE_MODE))
    {
        HAMLIB_TRACE;
        retcode = caps->set_split_mode(rig, tx_vfo, tx_mode, tx_width);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_mode(rig, tx_vfo, tx_mode, tx_width);
        }

        RETURNFUNC(retcode);
    }

    curr_vfo = routing.current_vfo;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: curr_vfo=%s, tx_vfo=%s\n", __func__,
              rig_strvfo(curr_vfo), rig_strvfo(tx_vfo));

    // Alternatively, use set_mode if mode is targetable
    if (caps->set_mode && ((caps->targetable_vfo & RIG_TARGETABLE_MODE)
                           || (rig->caps->rig_model == RIG_MODEL_NETRIGCTL)))
    {
        HAMLIB_TRACE;
        retcode = rig_set_mode(rig, tx_vfo, tx_mode, tx_width);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // some rigs exhibit undesirable flashing when swapping vfos in split
    // so we turn it off, do our thing, and turn split back on
    rx_vfo = vfo;

    if (tx_vfo == RIG_VFO_B || tx_vfo == RIG_VFO_SUB) { rx_vfo = RIG_VFO_A; }

    if (vfo == RIG_VFO_CURR && tx_vfo == RIG_VFO_B)    { rx_vfo = RIG_VFO_A; }
    else if (vfo == RIG_VFO_CURR && tx_vfo == RIG_VFO_A)    { rx_vfo = RIG_VFO_B; }
    else if (vfo == RIG_VFO_CURR && tx_vfo == RIG_VFO_MAIN) { rx_vfo = RIG_VFO_SUB; }
    else if (vfo == RIG_VFO_CURR && tx_vfo == RIG_VFO_SUB)  { rx_vfo = RIG_VFO_MAIN; }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): rx_vfo=%s, tx_vfo=%s\n", __func__,
              __LINE__, rig_strvfo(rx_vfo), rig_strvfo(tx_vfo));

    // If mode is not targetable, we will reuse cached mode/passband instead of trying to set them again
    rig_get_cache(rig, tx_vfo, &cache_freq, &cache_ms_freq, &cache_mode,
                  &cache_ms_mode, &cache_width, &cache_ms_width);

    if ((tx_mode == cache_mode || tx_mode == RIG_MODE_NONE)
            && (tx_width == cache_width || tx_width == RIG_PASSBAND_NOCHANGE))
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s(%d): mode=%s and width=%ld already set for vfo=%s, ignoring\n",
                  __func__, __LINE__, rig_strrmode(tx_mode), tx_width, rig_strvfo(tx_vfo));
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (tx_vfo & (RIG_VFO_CURR | RIG_VFO_TX))
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): Unhandled TXVFO=%s, tx_mode=%s\n", __func__,
                  __LINE__, rig_strvfo(tx_vfo), rig_strrmode(tx_mode));
    }

    // code below here should be dead code now -- but maybe we have VFO situation we need to handle
    if (caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        // special handling for netrigctl to avoid set_vfo
        retcode = caps->set_split_mode(rig, tx_vfo, tx_mode, tx_width);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_mode(rig, tx_vfo, tx_mode, tx_width);
        }

        RETURNFUNC(retcode);
    }

    // Assisted mode: Turn split off, swap VFOs and try either set_split_mode or set_mode
    rig_set_split_vfo(rig, rx_vfo, RIG_SPLIT_OFF, rx_vfo);

    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, tx_vfo);
    }
    else if (rig_has_vfo_op(rig, RIG_OP_TOGGLE) && caps->vfo_op)
    {
        retcode = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }
    else
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: rig does not have set_vfo or vfo_op. Assuming mode already set\n",
                  __func__);
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (caps->set_split_mode)
    {
        HAMLIB_TRACE;
        retcode = caps->set_split_mode(rig, vfo, tx_mode, tx_width);
    }
    else
    {
        HAMLIB_TRACE;
        retcode = caps->set_mode ? caps->set_mode(rig, RIG_VFO_CURR, tx_mode,
                  tx_width) : -RIG_ENIMPL;
    }

    if (retcode == RIG_OK)
    {
        rig_set_cache_mode(rig, tx_vfo, tx_mode, tx_width);
    }

    /* try and revert even if we had an error above */
    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        rc2 = caps->set_vfo(rig, rx_vfo);
    }
    else
    {
        rc2 = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    rig_set_split_vfo(rig, rx_vfo, RIG_SPLIT_ON, tx_vfo);

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief get the current split modes
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_mode   The location where to store the current transmit split mode
 * \param tx_width  The location where to store the current transmit split width
 *
 *  Retrieves the current split(TX) mode and passband.
 *  If the backend is unable to determine the width, the \a tx_width
 *  will be set to RIG_PASSBAND_NORMAL as a default.
 *  The value stored at \a tx_mode location equals RIG_MODE_NONE
 *  when the current mode of the VFO is not defined (e.g. blank memory).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_split_mode()
 */
int HAMLIB_API rig_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                                  pbwidth_t *tx_width)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    int retcode, rc2;
    vfo_t curr_vfo, tx_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!tx_mode || !tx_width)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    retcode = rig_get_split_read_routing(rig, vfo, &routing);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Split mode and filter width are not available if split is off
        *tx_mode = RIG_MODE_NONE;
        *tx_width = 0;
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    // Use get_split_mode directly if implemented and mode is targetable
    if (caps->get_split_mode && (caps->targetable_vfo & RIG_TARGETABLE_MODE))
    {
        HAMLIB_TRACE;

        if (rig_has_independent_main_sub_vfos(rig))
        {
            LOCK(1);
            retcode = caps->get_split_mode(rig, tx_vfo, tx_mode, tx_width);
            LOCK(0);
            RETURNFUNC(retcode);
        }

        retcode = caps->get_split_mode(rig, tx_vfo, tx_mode, tx_width);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_mode(rig, tx_vfo, *tx_mode, *tx_width);
        }

        RETURNFUNC(retcode);
    }

    // Alternatively, use get_mode if mode is targetable
    if (caps->get_mode && (caps->targetable_vfo & RIG_TARGETABLE_MODE))
    {
        HAMLIB_TRACE;
        retcode = caps->get_mode(rig, tx_vfo, tx_mode, tx_width);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_mode(rig, tx_vfo, *tx_mode, *tx_width);
        }

        RETURNFUNC(retcode);
    }

    // Assisted mode: Swap VFOs and try either get_split_mode or get_mode
    curr_vfo = routing.current_vfo;

    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, tx_vfo);
    }
    else if (rig_has_vfo_op(rig, RIG_OP_TOGGLE) && caps->vfo_op)
    {
        HAMLIB_TRACE;
        retcode = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }
    else
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (caps->get_split_mode)
    {
        HAMLIB_TRACE;
        retcode = caps->get_split_mode(rig, vfo, tx_mode, tx_width);
    }
    else
    {
        HAMLIB_TRACE;
        retcode = caps->get_mode ? caps->get_mode(rig, RIG_VFO_CURR, tx_mode,
                  tx_width) : -RIG_ENIMPL;
    }

    if (retcode == RIG_OK)
    {
        rig_set_cache_mode(rig, tx_vfo, *tx_mode, *tx_width);
    }

    /* try and revert even if we had an error above */
    if (caps->set_vfo)
    {
        HAMLIB_TRACE;
        rc2 = caps->set_vfo(rig, curr_vfo);
    }
    else
    {
        rc2 = caps->vfo_op(rig, vfo, RIG_OP_TOGGLE);
    }

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    if (*tx_width == RIG_PASSBAND_NORMAL && *tx_mode != RIG_MODE_NONE)
    {
        *tx_width = rig_passband_normal(rig, *tx_mode);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief set the split frequency and mode
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_freq The transmit frequency to set to
 * \param tx_mode   The transmit split mode to set to
 * \param tx_width The transmit split width to set to or the special
 * value RIG_PASSBAND_NOCHANGE which leaves the passband unchanged
 * from the current value or default for the mode determined by the
 * rig.
 *
 *  Sets the split(TX) frequency and mode.
 *
 *  This function maybe optimized on some rig back ends, where the TX
 *  VFO cannot be directly addressed, to reduce the number of times
 *  the rig VFOs have to be exchanged or swapped to complete this
 *  combined function.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_split_freq(), rig_set_split_mode(), rig_get_split_freq_mode()
 */
int HAMLIB_API rig_set_split_freq_mode(RIG *rig,
                                       vfo_t vfo,
                                       freq_t tx_freq,
                                       rmode_t tx_mode,
                                       pbwidth_t tx_width)
{
    const struct rig_caps *caps;
    vfo_t tx_vfo;
    struct rig_cache_routing_snapshot routing;
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }

    ELAPSED1;
    ENTERFUNC;

    caps = rig->caps;

    if (rig_has_independent_main_sub_vfos(rig) && caps->set_split_freq_mode)
    {
        LOCK(1);
        retcode = caps->set_split_freq_mode(rig, vfo, tx_freq, tx_mode, tx_width);
        LOCK(0);
        RETURNFUNC(retcode);
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    if (caps->rig_model == RIG_MODEL_K4NET && caps->set_split_freq_mode)
    {
        retcode = caps->set_split_freq_mode(rig, vfo, tx_freq, tx_mode, tx_width);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if ((rig_has_fixed_k3_split(caps) || caps->rig_model == RIG_MODEL_K4)
            && caps->set_split_freq_mode)
    {
        /* These rigs can address B directly before split is possible. */
        if (routing.ptt == RIG_PTT_OFF)
        {
            retcode = caps->set_split_freq_mode(rig, RIG_VFO_B, tx_freq,
                                                 tx_mode, tx_width);
        }
        else
        {
            retcode = rig_set_split_freq(rig, vfo, tx_freq);
        }
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Turn split on if not enabled already
        retcode = rig_set_split_vfo(rig, routing.current_vfo, RIG_SPLIT_ON, vfo_fixup(rig,
                                    RIG_VFO_OTHER, RIG_SPLIT_OFF));

        if (retcode != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error turning split on: result=%d\n", __func__,
                      retcode);
            ELAPSED2;
            RETURNFUNC(retcode);
        }
    }

    // TX VFO may change after enabling split
    rig_get_cache_routing_snapshot(rig, &routing);
    tx_vfo = routing.tx_vfo;

    vfo = vfo_fixup_current(rig, RIG_VFO_TX); // get the TX VFO
    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: vfo=%s, tx_freq=%.0f, tx_mode=%s, tx_width=%d\n", __func__,
              rig_strvfo(vfo), tx_freq, rig_strrmode(tx_mode), (int)tx_width);

    if (caps->set_split_freq_mode)
    {
#if 0
        freq_t tfreq;
        int retry = 3;
        int retcode2;
#endif

        HAMLIB_TRACE;
        retcode = caps->set_split_freq_mode(rig, tx_vfo, tx_freq, tx_mode, tx_width);
#if 0 // this verification seems to be causing bad behavior on some rigs

        // we query freq after set to ensure it really gets done
        do
        {
            retcode = caps->set_split_freq_mode(rig, tx_vfo, tx_freq, tx_mode, tx_width);
            retcode2 = rig_get_split_freq(rig, vfo, &tfreq);

            if (tfreq != tx_freq)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: txfreq!=tfreq %.0f!=%.0f, retry=%d, rc1=%d, rc2=%d\n", __func__, tx_freq,
                          tfreq, retry, retcode, retcode2);
                hl_usleep(50 * 1000); // 50ms sleep may help here
            }

            tfreq = tx_freq;
            retcode2 = RIG_OK;
        }
        while (tfreq != tx_freq && retry-- > 0 && retcode == RIG_OK
                && retcode2 == RIG_OK);

        if (tfreq != tx_freq) { retcode = -RIG_EPROTO; }

#endif

        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_freq(rig, tx_vfo, tx_freq);
            rig_set_cache_mode(rig, tx_vfo, tx_mode, tx_width);
        }

        RETURNFUNC(retcode);
    }
    else
    {
        HAMLIB_TRACE;
        retcode = rig_set_split_freq(rig, vfo, tx_freq);
    }

    if (RIG_OK == retcode)
    {
        rig_set_cache_freq(rig, vfo, tx_freq);

        HAMLIB_TRACE;
        retcode = rig_set_split_mode(rig, vfo, tx_mode, tx_width);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief get the current split frequency and mode
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param tx_freq The location where to store the current transmit frequency
 * \param tx_mode   The location where to store the current transmit split mode
 * \param tx_width  The location where to store the current transmit split width
 *
 *  Retrieves the current split(TX) frequency, mode and passband.
 *  If the backend is unable to determine the width, the \a tx_width
 *  will be set to RIG_PASSBAND_NORMAL as a default.
 *  The value stored at \a tx_mode location equals RIG_MODE_NONE
 *  when the current mode of the VFO is not defined (e.g. blank memory).
 *
 *  This function maybe optimized on some rig back ends, where the TX
 *  VFO cannot be directly addressed, to reduce the number of times
 *  the rig VFOs have to be exchanged or swapped to complete this
 *  combined function.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_split_freq(), rig_get_split_mode(), rig_set_split_freq_mode()
 */
int HAMLIB_API rig_get_split_freq_mode(RIG *rig,
                                       vfo_t vfo,
                                       freq_t *tx_freq,
                                       rmode_t *tx_mode,
                                       pbwidth_t *tx_width)
{
    const struct rig_caps *caps;
    struct rig_cache_routing_snapshot routing;
    vfo_t tx_vfo;
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!tx_freq || !tx_mode || !tx_width)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    retcode = rig_get_split_read_routing(rig, vfo, &routing);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // Always use the previously selected TX VFO for split. The targeted VFO will have no effect.
    tx_vfo = routing.tx_vfo;

    if (routing.split == RIG_SPLIT_OFF || tx_vfo == RIG_VFO_NONE
            || tx_vfo == RIG_VFO_CURR)
    {
        // Split frequency, mode and filter width are not available if split is off
        *tx_freq = 0;
        *tx_mode = RIG_MODE_NONE;
        *tx_width = 0;
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (caps->get_split_freq_mode)
    {
        retcode = caps->get_split_freq_mode(rig, tx_vfo, tx_freq, tx_mode, tx_width);
        ELAPSED2;

        if (retcode == RIG_OK)
        {
            rig_set_cache_freq(rig, tx_vfo, *tx_freq);
            rig_set_cache_mode(rig, tx_vfo, *tx_mode, *tx_width);
        }

        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = rig_get_split_freq(rig, vfo, tx_freq);

    if (RIG_OK == retcode)
    {
        HAMLIB_TRACE;
        retcode = rig_get_split_mode(rig, vfo, tx_mode, tx_width);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief set the split mode
 * \param rig   The rig handle
 * \param rx_vfo   The receive VFO
 * \param split The split mode to set to
 * \param tx_vfo    The transmit VFO
 *
 *  Sets the current split mode.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_split_vfo()
 */
int HAMLIB_API rig_set_split_vfo(RIG *rig,
                                 vfo_t rx_vfo,
                                 split_t split,
                                 vfo_t tx_vfo)
{
    const struct rig_caps *caps;
    int retcode;
    vfo_t curr_vfo;
    struct rig_cache_routing_snapshot routing;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    retcode = reconcile_k4_ptt(rig);
    if (retcode != RIG_OK) { return retcode; }

    caps = rig->caps;
    rig_get_cache_routing_snapshot(rig, &routing);

    ELAPSED1;
    ENTERFUNC;
    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: rx_vfo=%s, split=%d, tx_vfo=%s, cache.split=%d\n", __func__,
              rig_strvfo(rx_vfo), split, rig_strvfo(tx_vfo), routing.split);

    if (caps->set_split_vfo == NULL)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_has_independent_main_sub_vfos(rig))
    {
        LOCK(1);
        retcode = caps->set_split_vfo(rig, rx_vfo, split, tx_vfo);
        LOCK(0);
        RETURNFUNC(retcode);
    }

    if (routing.ptt)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: cannot execute when PTT is on\n", __func__);
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    if (rx_vfo == RIG_VFO_NONE || tx_vfo == RIG_VFO_NONE)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    if (rig_has_fixed_k3_split(caps))
    {
        /* The backend checks FT and publishes the actual fixed A/B routing. */
        if (tx_vfo == RIG_VFO_CURR || tx_vfo == RIG_VFO_TX
                || tx_vfo == RIG_VFO_OTHER)
        {
            tx_vfo = split == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A;
        }
        else if (tx_vfo == RIG_VFO_SUB)
        {
            tx_vfo = RIG_VFO_B;
        }

        retcode = caps->set_split_vfo(rig, rx_vfo, split, tx_vfo);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (rig_is_k4_family(rig))
    {
        /* K4 verifies fixed physical routing independently of its emulated VFO. */
        LOCK(1);
        rig_get_cache_routing_snapshot(rig, &routing);
        retcode = routing.ptt ? RIG_OK
                  : caps->set_split_vfo(rig, rx_vfo, split, tx_vfo);
        LOCK(0);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // We fix up vfos for non-satmode rigs only
    if (caps->has_get_func & RIG_FUNC_SATMODE)
    {
        if (tx_vfo == RIG_VFO_CURR)
        {
            tx_vfo = routing.current_vfo;
            rx_vfo = vfo_fixup_from_snapshot(
                rig, RIG_VFO_OTHER, split, &routing, __func__, __LINE__);
        }

        // Fix up only special cases to allow ambiguous parameters
        if (rx_vfo == tx_vfo)
        {
            switch (tx_vfo)
            {
            case RIG_VFO_MAIN:
                rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_SUB : RIG_VFO_MAIN;
                break;

            case RIG_VFO_A:
                rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_B : RIG_VFO_A;
                break;

            case RIG_VFO_SUB:
                rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_MAIN : RIG_VFO_SUB;
                break;

            case RIG_VFO_B:
                rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_A : RIG_VFO_B;
                break;

            default:
                tx_vfo = routing.current_vfo;
                rx_vfo = vfo_fixup_from_snapshot(
                    rig, RIG_VFO_OTHER, split, &routing,
                    __func__, __LINE__);
                break;
            }
        }

        rig_debug(RIG_DEBUG_TRACE,
                  "%s: rig supports satmode, not fixing up vfos: rx=%s tx=%s\n",
                  __func__, rig_strvfo(rx_vfo), rig_strvfo(tx_vfo));
    }
    else
    {
        switch (tx_vfo)
        {
        case RIG_VFO_MAIN:
            rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_SUB : RIG_VFO_MAIN;
            break;

        case RIG_VFO_A:
            rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_B : RIG_VFO_A;
            break;

        case RIG_VFO_SUB:
            rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_MAIN : RIG_VFO_SUB;
            break;

        case RIG_VFO_B:
            rx_vfo = split != RIG_SPLIT_OFF ? RIG_VFO_A : RIG_VFO_B;
            break;

        default:
            break;
        }

        rx_vfo = vfo_fixup_from_snapshot(
            rig, rx_vfo, split, &routing, __func__, __LINE__);
        tx_vfo = vfo_fixup_from_snapshot(
            rig, tx_vfo, split, &routing, __func__, __LINE__);

        rig_debug(RIG_DEBUG_VERBOSE, "%s: final rx_vfo=%s, tx_vfo=%s, split=%d\n",
                  __func__,
                  rig_strvfo(rx_vfo), rig_strvfo(tx_vfo), split);
    }

    // set rig to the the requested RX VFO
    HAMLIB_TRACE;

    if ((!(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
            && (!(caps->rig_model == RIG_MODEL_NETRIGCTL)))
    {
        rig_set_vfo(rig, rx_vfo);
        rig_get_cache_routing_snapshot(rig, &routing);
    }

    // Check if RX VFO is the currently active VFO and we don't need to change the VFO
    if (rx_vfo == RIG_VFO_CURR || rx_vfo == routing.current_vfo)
    {
        if (routing.split == split && routing.split_vfo == tx_vfo)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): split already on, ignoring\n", __func__,
                      __LINE__);
            RETURNFUNC(RIG_OK);
        }

        HAMLIB_TRACE;
        retcode = caps->set_split_vfo(rig, rx_vfo, split, tx_vfo);

        if (retcode == RIG_OK)
        {
            vfo_t published_tx_vfo = split == RIG_SPLIT_OFF
                                      ? routing.current_vfo : tx_vfo;
            rig_set_split_routing_state(
                rig, split, routing.current_vfo, published_tx_vfo);
        }

        ELAPSED2;
        RETURNFUNC(retcode);
    }

    // RX VFO change required

    if (!caps->set_vfo)
    {
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    curr_vfo = routing.current_vfo;
    HAMLIB_TRACE;

    if (!(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        retcode = caps->set_vfo(rig, rx_vfo);

        if (retcode != RIG_OK)
        {
            ELAPSED2;
            RETURNFUNC(retcode);
        }
    }

    HAMLIB_TRACE;
    retcode = caps->set_split_vfo(rig, rx_vfo, split, tx_vfo);

    /* try and revert VFO change even if we had an error above */
    if (!(caps->targetable_vfo & RIG_TARGETABLE_FREQ))
    {
        int rc2 = caps->set_vfo(rig, curr_vfo);

        if (RIG_OK == retcode)
        {
            /* Return the first error code */
            retcode = rc2;
        }
    }

    if (retcode == RIG_OK)
    {
        vfo_t published_rx_vfo;
        vfo_t published_tx_vfo;

        if (split == RIG_SPLIT_OFF)
        {
            if (caps->targetable_vfo & RIG_TARGETABLE_FREQ)
            {
                published_rx_vfo = rx_vfo;
            }
            else
            {
                published_rx_vfo = routing.current_vfo;
            }

            published_tx_vfo = published_rx_vfo;
        }
        else
        {
            published_rx_vfo = rx_vfo;
            published_tx_vfo = tx_vfo;
        }

        rig_set_split_routing_state(
            rig, split, published_rx_vfo, published_tx_vfo);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


static int rig_get_split_vfo_unlocked(RIG *rig, vfo_t vfo, split_t *split,
                                       vfo_t *tx_vfo);

/**
 * \brief get the current split mode
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param split The location where to store the current split mode
 * \param tx_vfo    The transmit VFO
 *
 *  Retrieves the current split mode.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_split_vfo()
 */
int HAMLIB_API rig_get_split_vfo(RIG *rig,
                                 vfo_t vfo,
                                 split_t *split,
                                 vfo_t *tx_vfo)
{
    int retcode;
    bool needs_lock;

    if (CHECK_RIG_ARG(rig)) { return -RIG_EINVAL; }

    needs_lock = rig_is_k4_family(rig)
                 || rig_has_independent_main_sub_vfos(rig);

    if (needs_lock) { rig_lock(rig, 1); }

    retcode = rig_get_split_vfo_unlocked(rig, vfo, split, tx_vfo);

    if (needs_lock) { rig_lock(rig, 0); }

    return retcode;
}

static int rig_get_split_vfo_unlocked(RIG *rig, vfo_t vfo, split_t *split,
                                      vfo_t *tx_vfo)
{
    const struct rig_caps *caps;
    struct rig_state *rs;
    int retcode;
    int cache_ms;
    int cache_timeout_ms;
    bool use_cache;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;

    if (!split || !tx_vfo)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: split or tx_vfo is null, split=%p, tx_vfo=%p\n",
                  __func__, split, tx_vfo);
        ELAPSED2;
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;
    rs = STATE(rig);

    // See comments in rig_get_freq
    use_cache = morse_busy_load(rs);
    rig_get_cache_split(rig, split, tx_vfo, &cache_ms, &cache_timeout_ms);

    if (caps->get_split_vfo == NULL || use_cache)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: ?get_split_vfo=%d use_cache=%d\n", __func__,
                  caps->get_split_vfo != NULL, use_cache);
        // if we can't get the vfo we will return whatever we have cached
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: cache check age=%dms\n", __func__, cache_ms);

    /* A newly initialized or reopened K3 has no known split routing. */
    if (cache_ms < cache_timeout_ms && !rig_has_independent_main_sub_vfos(rig)
            && (!rig_has_k3_split_readback(rig)
                || (*tx_vfo != RIG_VFO_NONE && *tx_vfo != RIG_VFO_CURR)))
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache hit age=%dms, split=%d, tx_vfo=%s\n",
                  __func__, cache_ms, *split, rig_strvfo(*tx_vfo));
        ELAPSED2;
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: cache miss age=%dms\n", __func__, cache_ms);
    }

    HAMLIB_TRACE;
    retcode = caps->get_split_vfo(rig, vfo, split, tx_vfo);

    if (retcode == RIG_OK)
    {
        struct rig_cache_routing_snapshot routing;

        rig_get_cache_routing_snapshot(rig, &routing);
        rig_set_split_routing_state(
            rig, *split, routing.rx_vfo, *tx_vfo);
        rig_debug(RIG_DEBUG_TRACE, "%s(%d): cache.split=%d\n", __func__, __LINE__,
                  *split);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief set the RIT
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rit   The RIT offset to adjust to
 *
 *  Sets the RIT offset in Hz. Zero clears the offset. The effect on
 *  RIT activation depends on the rig. Where supported, use rig_set_func()
 *  with RIG_FUNC_RIT to enable or disable RIT explicitly.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_rit()
 */
int HAMLIB_API rig_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_rit == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_RITXIT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_rit(rig, vfo, rit);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    retcode = caps->set_rit(rig, vfo, rit);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief get the current RIT offset
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param rit   The location where to store the current RIT offset
 *
 *  Retrieves the current RIT offset.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_rit()
 */
int HAMLIB_API rig_get_rit(RIG *rig, vfo_t vfo, shortfreq_t *rit)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!rit)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_rit == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_RITXIT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_rit(rig, vfo, rit);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->get_rit(rig, vfo, rit);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief set the XIT
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param xit   The XIT offset to adjust to
 *
 *  Sets the XIT offset in Hz. Zero clears the offset. The effect on
 *  XIT activation depends on the rig. Where supported, use rig_set_func()
 *  with RIG_FUNC_XIT to enable or disable XIT explicitly.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_xit()
 */
int HAMLIB_API rig_set_xit(RIG *rig, vfo_t vfo, shortfreq_t xit)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_xit == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_RITXIT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_xit(rig, vfo, xit);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    retcode = caps->set_xit(rig, vfo, xit);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief get the current XIT offset
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param xit   The location where to store the current XIT offset
 *
 *  Retrieves the current XIT offset.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_xit()
 */
int HAMLIB_API rig_get_xit(RIG *rig, vfo_t vfo, shortfreq_t *xit)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!xit)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_xit == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_RITXIT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_xit(rig, vfo, xit);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->get_xit(rig, vfo, xit);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief set the Tuning Step
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ts    The tuning step to set to
 *
 *  Sets the Tuning Step.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_ts()
 */
int HAMLIB_API rig_set_ts(RIG *rig, vfo_t vfo, shortfreq_t ts)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_ts == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_ts(rig, vfo, ts);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->set_ts(rig, vfo, ts);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief get the current Tuning Step
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ts    The location where to store the current tuning step
 *
 *  Retrieves the current tuning step.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_ts()
 */
int HAMLIB_API rig_get_ts(RIG *rig, vfo_t vfo, shortfreq_t *ts)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!ts)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_ts == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_ts(rig, vfo, ts);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->get_ts(rig, vfo, ts);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief set the antenna
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ant   The antenna to select
 * \param option An option that the ant command for the rig recognizes
 *
 *  Select the antenna connector.
\code
    rig_set_ant(rig, RIG_VFO_CURR, RIG_ANT_1);  // apply to both TX&RX
    rig_set_ant(rig, RIG_VFO_RX, RIG_ANT_2);
\endcode
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_ant()
 */
int HAMLIB_API rig_set_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t option)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->set_ant == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->targetable_vfo & RIG_TARGETABLE_ANT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->set_ant(rig, vfo, ant, option);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->set_ant(rig, vfo, ant, option);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief get the current antenna
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ant   The antenna to query option for
 * \param option  The option value for the antenna, rig specific.
 * \param ant_curr  The currently selected antenna
 * \param ant_tx  The currently selected TX antenna
 * \param ant_rx  The currently selected RX antenna
 *
 *  Retrieves the current antenna.
 *
 *  If \a ant_tx and/or \a ant_rx are unused by the rig they will be set to
 *  RIG_ANT_UNKNOWN and only \a ant_curr will be set.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_ant()
 */
int HAMLIB_API rig_get_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t *option,
                           ant_t *ant_curr, ant_t *ant_tx, ant_t *ant_rx)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (ant_curr == NULL || ant_tx == NULL || ant_rx == NULL)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: null pointer in ant_curr=%p, ant_tx=%p, ant_rx=%p\n", __func__, ant_curr,
                  ant_tx, ant_rx);
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->get_ant == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    /* Set antenna default to unknown and clear option.
     * So we have sane defaults for all backends */
    *ant_tx = *ant_rx = *ant_curr = RIG_ANT_UNKNOWN;
    option->i = 0;

    if ((caps->targetable_vfo & RIG_TARGETABLE_ANT)
            || rig_vfo_is_current(rig, vfo))
    {
        HAMLIB_TRACE;
        retcode = caps->get_ant(rig, vfo, ant, option, ant_curr, ant_tx, ant_rx);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    HAMLIB_TRACE;
    retcode = caps->get_ant(rig, vfo, ant, option, ant_curr, ant_tx, ant_rx);
    retcode = finish_vfo(rig, &scope, retcode);

    RETURNFUNC(retcode);
}


/**
 * \brief conversion utility from relative range to absolute in mW
 * \param rig   The rig handle
 * \param mwpower   The location where to store the converted power in mW
 * \param power The relative power
 * \param freq  The frequency where the conversion should take place
 * \param mode  The mode where the conversion should take place
 *
 *  Converts a power value expressed in a range on a [0.0 .. 1.0] relative
 *  scale to the real transmit power in milli Watts the radio would emit.
 *  The \a freq and \a mode where the conversion should take place must be
 *  also provided since the relative power is peculiar to a specific
 *  freq and mode range of the radio.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_mW2power()
 */
int HAMLIB_API rig_power2mW(RIG *rig,
                            unsigned int *mwpower,
                            float power,
                            freq_t freq,
                            rmode_t mode)
{
    const freq_range_t *txrange;
    char buf[32];

    if (!rig || !rig->caps || !mwpower || power < 0.0 || power > 1.0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps or mwpower or power is funky\n",
                  __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (rig->caps->power2mW != NULL)
    {
        RETURNFUNC(rig->caps->power2mW(rig, mwpower, power, freq, mode));
    }

    txrange = rig_get_range(STATE(rig)->tx_range_list, freq, mode);

    // check all the range lists
    if (txrange == NULL) { txrange = rig_get_range(rig->caps->tx_range_list1, freq, mode); }

    if (txrange == NULL) { txrange = rig_get_range(rig->caps->tx_range_list2, freq, mode); }

    if (txrange == NULL) { txrange = rig_get_range(rig->caps->tx_range_list3, freq, mode); }

    if (txrange == NULL) { txrange = rig_get_range(rig->caps->tx_range_list4, freq, mode); }

    if (txrange == NULL) { txrange = rig_get_range(rig->caps->tx_range_list5, freq, mode); }

    if (txrange == NULL)
    {
        /*
         * freq is not on the tx range!
         */
        rig_debug(RIG_DEBUG_ERR, "%s: freq not in tx range\n", __func__);
        RETURNFUNC(-RIG_EINVAL);
    }


    snprintf(buf, sizeof(buf), "%.0f", power * txrange->high_power);
    *mwpower = atoi(buf);
    //*mwpower = (unsigned int)(power * txrange->high_power);

    RETURNFUNC(RIG_OK);
}


/**
 * \brief conversion utility from absolute in mW to relative range
 * \param rig   The rig handle
 * \param power The location where to store the converted relative power
 * \param mwpower   The power in mW
 * \param freq  The frequency where the conversion should take place
 * \param mode  The mode where the conversion should take place
 *
 * Converts a power value expressed in the real transmit power in milli Watts
 * the radio would emit to a range on a [0.0 .. 1.0] relative scale.
 * The \a freq and \a mode where the conversion should take place must be
 * also provided since the relative power is peculiar to a specific
 * freq and mode range of the radio.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_power2mW()
 */
int HAMLIB_API rig_mW2power(RIG *rig,
                            float *power,
                            unsigned int mwpower,
                            freq_t freq,
                            rmode_t mode)
{
    const freq_range_t *txrange;
    int limited = 0;

    if (!rig || !rig->caps || !power || mwpower == 0)
    {
        return -RIG_EINVAL;
    }

    ENTERFUNC2;

    if (rig->caps->mW2power != NULL)
    {
        RETURNFUNC2(rig->caps->mW2power(rig, power, mwpower, freq, mode));
    }

    txrange = rig_get_range(STATE(rig)->tx_range_list, freq, mode);

    if (!txrange)
    {
        /*
         * freq is not on the tx range!
         */
        RETURNFUNC2(-RIG_EINVAL);  /* could be RIG_EINVAL ? */
    }

    if (txrange->high_power == 0)
    {
        *power = 0.0;
        RETURNFUNC2(RIG_OK);
    }

    *power = (float)mwpower / (float) txrange->high_power;

    if (*power > 1.0)
    {
        *power = 1.0;
        limited = 1;
    }
    else if (*power < 0.0)
    {
        *power = 0;
        limited = 1;
    }

    RETURNFUNC2(limited ? RIG_ETRUNC : RIG_OK);
}


/**
 * \brief get the best frequency resolution of the rig
 * \param rig   The rig handle
 * \param mode  The mode where the conversion should take place
 *
 *  Returns the best frequency resolution of the rig, for a given \a mode.
 *
 * \return the frequency resolution in Hertz if the operation
 * has been successful, otherwise a negative value if an error occurred.
 *
 */
shortfreq_t HAMLIB_API rig_get_resolution(RIG *rig, rmode_t mode)
{
    const struct rig_state *rs;

    if (!rig || !rig->caps || !mode)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps or mode is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    rs = STATE(rig);

    for (int i = 0; i < HAMLIB_TSLSTSIZ && rs->tuning_steps[i].ts; i++)
    {
        if (rs->tuning_steps[i].modes & mode)
        {
            RETURNFUNC(rs->tuning_steps[i].ts);
        }
    }

    RETURNFUNC(-RIG_EINVAL);
}


/**
 * \brief turn on/off the radio
 * \param rig   The rig handle
 * \param status    The status to set to
 *
 * turns on/off the radio.
 * See #RIG_POWER_ON, #RIG_POWER_OFF and #RIG_POWER_STANDBY defines
 * for the \a status.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_get_powerstat()
 */
int HAMLIB_API rig_set_powerstat(RIG *rig, powerstat_t status)
{
    int retcode;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called status=%d\n", __func__, status);

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;
    ELAPSED1;

    if (rig->caps->set_powerstat == NULL)
    {
        rig_debug(RIG_DEBUG_WARN, "%s set_powerstat not implemented\n", __func__);
        STATE(rig)->powerstat =
            RIG_POWER_ON;  // assume we are on if we can't set_powerstat
        RETURNFUNC(-RIG_ENAVAIL);
    }

    HAMLIB_TRACE;
    retcode = rig->caps->set_powerstat(rig, status);

    if (retcode == RIG_OK)
    {
        STATE(rig)->powerstat = status;
    }

    // if anything is queued up flush it
    rig_flush_force(RIGPORT(rig), 1);
    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief get the on/off status of the radio
 * \param rig   The rig handle
 * \param status    The location where to store the current status
 *
 *  Retrieve the status of the radio. See #RIG_POWER_ON, #RIG_POWER_OFF and
 *  #RIG_POWER_STANDBY defines for the \a status.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_set_powerstat()
 */
int HAMLIB_API rig_get_powerstat(RIG *rig, powerstat_t *status)
{
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        *status = RIG_POWER_ON; // default to power on if not available
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!status)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    if (rig->caps->get_powerstat == NULL)
    {
        *status = RIG_POWER_ON; // default to power if not available
        RETURNFUNC(RIG_OK);
    }

    *status = RIG_POWER_OFF; // default now to power off until proven otherwise in get_powerstat
    HAMLIB_TRACE;
    retcode = rig->caps->get_powerstat(rig, status);

    if (retcode == RIG_OK)
    {
        STATE(rig)->powerstat = *status;
    }
    else if (!rig_has_independent_main_sub_vfos(rig))
    {
        // if failed, assume power is on
        *status = RIG_POWER_ON;
    }

    RETURNFUNC(retcode);
}


/**
 * \brief reset the radio
 * \param rig   The rig handle
 * \param reset The reset operation to perform
 *
 *  Resets the radio.
 *  See #RIG_RESET_NONE, #RIG_RESET_SOFT and #RIG_RESET_MCALL defines
 *  for the \a reset.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_reset(RIG *rig, reset_t reset)
{
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (rig->caps->reset == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    retcode = rig->caps->reset(rig, reset);
    RETURNFUNC(retcode);
}


//! @cond Doxygen_Suppress
extern int rig_probe_first(hamlib_port_t *p);

extern int rig_probe_all_backends(hamlib_port_t *p,
                                  rig_probe_func_t cfunc,
                                  rig_ptr_t data);
//! @endcond


/**
 * \brief try to guess a rig
 * \param port      A pointer describing a port linking the host to the rig
 *
 *  Try to guess what is the model of the first rig attached to the port.
 *  It can be very buggy, and mess up the radio at the other end.
 *  (but fun if it works!)
 *
 * \warning this is really Experimental, It has been tested only
 * with IC-706MkIIG. any feedback welcome! --SF
 *
 * \return the rig model id according to the rig_model_t type if found,
 * otherwise RIG_MODEL_NONE if unable to determine rig model.
 */
rig_model_t HAMLIB_API rig_probe(hamlib_port_t *port)
{
    if (!port)
    {
        return (RIG_MODEL_NONE);
    }

    return rig_probe_first(port);
}


/**
 * \brief try to guess rigs
 * \param port  A pointer describing a port linking the host to the rigs
 * \param cfunc Function to be called each time a rig is found
 * \param data  Arbitrary data passed to cfunc
 *
 *  Try to guess what are the model of all rigs attached to the port.
 *  It can be very buggy, and mess up the radio at the other end.
 *  (but fun if it works!)
 *
 * \warning this is really Experimental, It has been tested only
 * with IC-706MkIIG. any feedback welcome! --SF
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 */
int HAMLIB_API rig_probe_all(hamlib_port_t *port,
                             rig_probe_func_t cfunc,
                             rig_ptr_t data)
{
    if (!port)
    {
        return (-RIG_EINVAL);
    }

    return rig_probe_all_backends(port, cfunc, data);
}


/**
 * \brief check retrieval ability of VFO operations
 * \param rig   The rig handle
 * \param op    The VFO op
 *
 *  Checks if a rig is capable of executing a VFO operation.
 *  Since the \a op is an OR'ed bitmap argument, more than
 *  one op can be checked at the same time.
 *
 *  EXAMPLE: if (rig_has_vfo_op(my_rig, RIG_OP_CPY)) disp_VFOcpy_btn();
 *
 * \return a bit map mask of supported op settings that can be retrieved,
 * otherwise 0 if none supported.
 *
 * \sa rig_vfo_op()
 */
vfo_op_t HAMLIB_API rig_has_vfo_op(RIG *rig, vfo_op_t op)
{
    int retcode;

    if (!rig || !rig->caps)
    {
        return (0);
    }

    retcode = STATE(rig)->vfo_ops & op;
    return retcode;
}

static bool named_vfo_target(vfo_t vfo)
{
    /* MEM and VFO are mode selections, not temporary receiver targets. */
    return vfo & (RIG_VFO_MAIN | RIG_VFO_SUB | RIG_VFO_A | RIG_VFO_B | VFO_DUAL);
}

/**
 * \brief perform Memory/VFO operations
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param op    The Memory/VFO operation to perform
 *
 *  Performs Memory/VFO operation.
 *  See #vfo_op_t for more information.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_has_vfo_op()
 */
int HAMLIB_API rig_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op)
{
    const struct rig_caps *caps;
    int retcode, rc2;
    vfo_t curr_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;
    ELAPSED1;


    caps = rig->caps;

    if (caps->vfo_op == NULL || rig_has_vfo_op(rig, op) == 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: vfo_op=%p, has_vfo_op=%d\n", __func__,
                  caps->vfo_op, rig_has_vfo_op(rig, op));
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if ((caps->rig_model == RIG_MODEL_K3 || caps->rig_model == RIG_MODEL_K3S
            || rig_is_k4_family(rig))
            && (op == RIG_OP_UP || op == RIG_OP_DOWN))
    {
        // K3 and K4 steps address A or B directly, without changing the active VFO.
        retcode = caps->vfo_op(rig, vfo_fixup_current(rig, vfo), op);
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (rig_has_independent_main_sub_vfos(rig) && vfo != RIG_VFO_CURR
            && (op == RIG_OP_XCHG || named_vfo_target(vfo)))
    {
        struct rig_vfo_scope scope;
        retcode = prepare_vfo(rig, vfo, &scope);

        if (retcode == RIG_OK)
        {
            retcode = caps->vfo_op(rig, vfo, op);

            /* Letters move with the bands. Unless the exchange was rejected,
             * only the original receiver can safely be restored. */
            if (op == RIG_OP_XCHG && retcode != -RIG_ERJCTED)
            {
                rig_restore_receiver_only(&scope);
            }

            retcode = finish_vfo(rig, &scope, retcode);
        }

        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (vfo == RIG_VFO_CURR || vfo == rig_get_current_vfo_state(rig)
            || (vfo == RIG_VFO_MEM && rig_has_independent_main_sub_vfos(rig)))
    {
        retcode = caps->vfo_op(rig, vfo, op);

        if (retcode == RIG_OK
                && (op == RIG_OP_TOGGLE || op == RIG_OP_XCHG))
        {
            rig_invalidate_cache_vfo(rig);
        }

        ELAPSED2;
        RETURNFUNC(retcode);
    }

    if (!caps->set_vfo)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: no set_vfo\n", __func__);
        ELAPSED2;
        RETURNFUNC(-RIG_ENAVAIL);
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    HAMLIB_TRACE;
    retcode = caps->set_vfo(rig, vfo);

    if (retcode != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC(retcode);
    }

    retcode = caps->vfo_op(rig, vfo, op);
    /* try and revert even if we had an error above */
    HAMLIB_TRACE;
    rc2 = caps->set_vfo(rig, curr_vfo);

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    if (retcode == RIG_OK)
    {
        rig_set_current_vfo_state(rig, curr_vfo);
    }

    ELAPSED2;
    RETURNFUNC(retcode);
}


/**
 * \brief check availability of scanning functions
 * \param rig   The rig handle
 * \param scan  The scan op
 *
 *  Checks if a rig is capable of performing a scan operation.
 *  Since the \a scan parameter is an OR'ed bitmap argument, more than
 *  one op can be checked at the same time.
 *
 *  EXAMPLE: if (rig_has_scan(my_rig, RIG_SCAN_PRIO)) disp_SCANprio_btn();
 *
 * \return a bit map of supported scan settings that can be retrieved,
 * otherwise 0 if none supported.
 *
 * \sa rig_scan()
 */
scan_t HAMLIB_API rig_has_scan(RIG *rig, scan_t scan)
{
    int retcode;

    if (!rig || !rig->caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is NULL\n", __func__);
        return (0);
    }

    ENTERFUNC;

    retcode = rig->caps->scan_ops & scan;
    RETURNFUNC(retcode);
}


/**
 * \brief perform Memory/VFO operations
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param scan  The scanning operation to perform
 * \param ch    Optional channel argument used for the scan.
 *
 *  Performs scanning operation.
 *  See #scan_t for more information.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \sa rig_has_scan()
 */
int HAMLIB_API rig_scan(RIG *rig, vfo_t vfo, scan_t scan, int ch)
{
    const struct rig_caps *caps;
    int retcode, rc2;
    vfo_t curr_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->scan == NULL
            || (scan != RIG_SCAN_STOP && !rig_has_scan(rig, scan)))
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_has_independent_main_sub_vfos(rig) && named_vfo_target(vfo))
    {
        struct rig_vfo_scope scope;
        retcode = prepare_vfo(rig, vfo, &scope);

        if (retcode == RIG_OK)
        {
            retcode = caps->scan(rig, vfo, scan, ch);

            /* Starting a scan can enter memory mode. Selecting a letter
             * to restore it would immediately stop the scan. */
            if (scan != RIG_SCAN_STOP)
            {
                rig_restore_receiver_only(&scope);

                if (scope.saved_vfo)
                {
                    rig_set_current_vfo_state(rig, scope.saved_vfo);
                }
            }

            retcode = finish_vfo(rig, &scope, retcode);
        }

        RETURNFUNC(retcode);
    }

    if (vfo == RIG_VFO_CURR
            || vfo == rig_get_current_vfo_state(rig))
    {
        retcode = caps->scan(rig, vfo, scan, ch);
        RETURNFUNC(retcode);
    }

    if (!caps->set_vfo)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    HAMLIB_TRACE;
    retcode = caps->set_vfo(rig, vfo);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    retcode = caps->scan(rig, vfo, scan, ch);
    /* try and revert even if we had an error above */
    HAMLIB_TRACE;
    rc2 = caps->set_vfo(rig, curr_vfo);

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    RETURNFUNC(retcode);
}


/**
 * \brief send DTMF digits
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param digits    Digits to be send
 *
 *  Sends DTMF digits.
 *  See DTMF change speed, etc. (TODO).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_send_dtmf(RIG *rig, vfo_t vfo, const char *digits)
{
    const struct rig_caps *caps;
    int retcode, rc2;
    vfo_t curr_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!digits)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->send_dtmf == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (vfo == RIG_VFO_CURR
            || vfo == rig_get_current_vfo_state(rig))
    {
        retcode = caps->send_dtmf(rig, vfo, digits);
        RETURNFUNC(retcode);
    }

    if (!caps->set_vfo)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    HAMLIB_TRACE;
    retcode = caps->set_vfo(rig, vfo);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    retcode = caps->send_dtmf(rig, vfo, digits);
    /* try and revert even if we had an error above */
    HAMLIB_TRACE;
    rc2 = caps->set_vfo(rig, curr_vfo);

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    RETURNFUNC(retcode);
}


/**
 * \brief receive DTMF digits
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param digits    Location where the digits are to be stored
 * \param length    in: max length of buffer, out: number really read.
 *
 *  Receives DTMF digits (not blocking).
 *  See DTMF change speed, etc. (TODO).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_recv_dtmf(RIG *rig, vfo_t vfo, char *digits, int *length)
{
    const struct rig_caps *caps;
    int retcode, rc2;
    vfo_t curr_vfo;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!digits || !length)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->recv_dtmf == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (vfo == RIG_VFO_CURR
            || vfo == rig_get_current_vfo_state(rig))
    {
        retcode = caps->recv_dtmf(rig, vfo, digits, length);
        RETURNFUNC(retcode);
    }

    if (!caps->set_vfo)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    HAMLIB_TRACE;
    retcode = caps->set_vfo(rig, vfo);

    if (retcode != RIG_OK)
    {
        RETURNFUNC(retcode);
    }

    retcode = caps->recv_dtmf(rig, vfo, digits, length);
    /* try and revert even if we had an error above */
    HAMLIB_TRACE;
    rc2 = caps->set_vfo(rig, curr_vfo);

    if (RIG_OK == retcode)
    {
        /* Return the first error code */
        retcode = rc2;
    }

    RETURNFUNC(retcode);
}


/* The panel can change receiver while text is waiting in the queue. */
static int check_live_morse_mode(RIG *rig)
{
    rmode_t mode;
    pbwidth_t width;
    int ret = rig->caps->get_mode(rig, RIG_VFO_CURR, &mode, &width);

    if (ret != RIG_OK) { return ret; }

    return mode & (RIG_MODE_CW | RIG_MODE_CWR) ? RIG_OK : -RIG_EINVAL;
}

/* The most text a backend takes in one send_morse() call. */
static int morse_chunk_size(const RIG *rig)
{
    // 20 is the shortest length any rig's CW command accepts
    return rig->caps->morse_qsize > 0 ? rig->caps->morse_qsize : 20;
}

/*
 * Hands msg to the backend in pieces it can take, under the rig lock.
 * A backend sends at most morse_chunk_size() characters per call and
 * reports success for them, so a longer text would lose its tail.
 * The text is filtered as the queue filters it (hl_morse_char()) first:
 * on the FTX-1, "2\n" must play memory 2 here too, not be stored as text.
 * A send to another VFO switches to it and back under the same lock, so
 * no other call sees the rig on the wrong VFO in between; text for the
 * current VFO goes to the Morse queue if there is one.  seq is the stop
 * count rig_send_morse() was called under: a stop since then drops msg.
 */
static int morse_send_direct(RIG *rig, vfo_t vfo, const char *msg, int seq)
{
    const struct rig_caps *caps = rig->caps;
    const int chunk = morse_chunk_size(rig);
    int len = 0;
    int retcode = RIG_OK;
    int switch_vfo;
    struct rig_vfo_scope scope;
    char *text = malloc(strlen(msg) + 1);
    char *piece;

    if (text == NULL)
    {
        return -RIG_ENOMEM;
    }

    for (; *msg != '\0'; msg++)
    {
        if (hl_morse_char(*msg))
        {
            text[len++] = *msg;
        }
    }

    text[len] = '\0';
    piece = text;

    // Nothing left to send: no reason to touch the rig or its VFO.
    if (len == 0)
    {
        free(text);
        return RIG_OK;
    }

    morse_checkpoint(rig, MORSE_BEFORE_SEND_LOCK);
    retcode = morse_send_lock(rig, seq);

    if (retcode != RIG_OK)
    {
        free(text);
        return retcode;
    }

    // A stop that came while this send waited for the lock: nothing will be
    // sent, so leave the VFO alone too.
    if (rig_morse_abort_requested(rig))
    {
        LOCK(0);
        free(text);
        return RIG_OK;
    }

    if (morse_is_closing(rig))
    {
        LOCK(0);
        free(text);
        return -RIG_EINVAL;
    }

    switch_vfo = vfo != RIG_VFO_CURR && (rig_has_independent_main_sub_vfos(rig)
                                         || vfo != rig_get_current_vfo_state(rig));

    // The rig is on that VFO and no other send can move it now: the Morse
    // thread sends there, after the text already queued.
    if (!switch_vfo)
    {
        enum morse_queue_result queue_res =
            morse_try_queue_issued(rig, text, seq, &retcode);

        if (queue_res == MORSE_QUEUE_HANDLED)
        {
            LOCK(0);
            free(text);
            return retcode;
        }

        if (queue_res == MORSE_QUEUE_CLOSING)
        {
            LOCK(0);
            free(text);
            return -RIG_EINVAL;
        }
    }

    if (switch_vfo) { retcode = prepare_vfo(rig, vfo, &scope); }

    // Switch back only from a VFO the rig is known to be on.
    switch_vfo = switch_vfo && retcode == RIG_OK;

    while (len > 0 && retcode == RIG_OK && !rig_morse_abort_requested(rig))
    {
        if (rig_has_independent_main_sub_vfos(rig))
        {
            retcode = check_live_morse_mode(rig);

            if (retcode != RIG_OK || rig_morse_abort_requested(rig)) { break; }
        }

        int n = morse_next_chunk(len, chunk);
        char next = piece[n];

        piece[n] = '\0';
        retcode = caps->send_morse(rig, vfo, piece);
        piece[n] = next;
        piece += n;
        len -= n;
    }

    if (switch_vfo)
    {
        scope.message_accepted = retcode == RIG_OK && len == 0;
        retcode = finish_vfo(rig, &scope, retcode);
    }

    LOCK(0);
    free(text);
    return retcode;
}

/**
 * \brief send morse code
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param msg   Message to be sent
 *
 *  Sends morse message.
 *  See keyer change speed, etc. (TODO).
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \retval -RIG_BUSBUSY  a text that goes to the radio directly (no Morse
 * thread, or another VFO) while rig_stop_morse() waits for the rig lock the
 * caller holds with rig_lock(): nothing was sent; release the lock and retry.
 *
 */
int HAMLIB_API rig_send_morse(RIG *rig, vfo_t vfo, const char *msg)
{
    const struct rig_caps *caps;
    int retcode = -RIG_EINTERNAL;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!msg)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    caps = rig->caps;

    if (caps->send_morse == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (caps->get_mode == NULL)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig does not have get_mode\n", __func__);
        RETURNFUNC(-RIG_EINVAL);
    }

    // Taken before the mode query, which may wait for the rig lock and the
    // radio: a stop that comes meanwhile drops this text.
    int seq = morse_send_issued(rig);

    if (!rig_has_independent_main_sub_vfos(rig))
    {
        rmode_t mode = RIG_MODE_NONE;
        pbwidth_t width;
        rig_get_mode(rig, RIG_VFO_CURR, &mode, &width);

        if ((mode & (RIG_MODE_CW | RIG_MODE_CWR)) == 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: rig is in mode %s, not in CW/CWR mode\n",
                      __func__, rig_strrmode(mode));
            RETURNFUNC(-RIG_EINVAL);
        }
    }

    // The Morse thread sends to the current VFO.  Without one (rig opened
    // with skip_init) there is no queue, so the text goes directly; so does
    // text for a named VFO, which morse_send_direct() queues only if that
    // VFO is current once it holds the rig lock: before, another send may
    // have switched the rig to it for a moment.
    if (vfo == RIG_VFO_CURR)
    {
        enum morse_queue_result queue_res;

        if (rig_has_independent_main_sub_vfos(rig)
                && morse_handler_is_running(STATE(rig)))
        {
            retcode = morse_send_lock(rig, seq);

            if (retcode != RIG_OK) { RETURNFUNC(retcode); }

            retcode = check_live_morse_mode(rig);
            LOCK(0);

            if (retcode != RIG_OK) { RETURNFUNC(retcode); }
        }

        morse_checkpoint(rig, MORSE_BEFORE_QUEUE_PUSH);
        queue_res = morse_try_queue_issued(rig, msg, seq, &retcode);

        if (queue_res == MORSE_QUEUE_HANDLED)
        {
            RETURNFUNC(retcode);
        }

        if (queue_res == MORSE_QUEUE_CLOSING)
        {
            RETURNFUNC(-RIG_EINVAL);
        }
    }

    retcode = morse_send_direct(rig, vfo, msg, seq);

    RETURNFUNC(retcode);
}

/* Runs the backend's stop_morse() on vfo, under the rig lock. */
static int morse_stop_backend(RIG *rig, vfo_t vfo)
{
    const struct rig_caps *caps = rig->caps;
    struct rig_vfo_scope scope;
    int retcode;

    /* The IC-9700 has one keyer. Stopping it must work while keyed,
     * when a temporary receiver selection would be refused. */
    if (rig_has_independent_main_sub_vfos(rig) || vfo == RIG_VFO_CURR
            || vfo == rig_get_current_vfo_state(rig))
    {
        return caps->stop_morse(rig, vfo);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (retcode != RIG_OK)
    {
        return retcode;
    }

    retcode = caps->stop_morse(rig, vfo);
    return finish_vfo(rig, &scope, retcode);
}

/**
 * \brief stop morse code
 * \param rig   The rig handle
 * \param vfo   The target VFO
 *
 *  Stops the send morse message.  Text still queued is discarded and a
 *  send in progress gives up, even on a rig that has no stop command of
 *  its own; -RIG_ENAVAIL then reports that the radio was not told to stop.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_stop_morse(RIG *rig, vfo_t vfo)
{
    const struct rig_caps *caps;
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    // A send in progress holds the rig lock, maybe while it waits for the
    // radio; this tells it to give up so the stop can get through.  Text
    // the Morse thread has already taken from the queue is dropped too,
    // and no send enters the backend until the backend stop has run.
    // A rig without a backend stop (TS-480, TS-2000) still gets this, and
    // waits for the lock only so the send it stopped has let go of it.
    morse_stop_begin(rig);
    morse_checkpoint(rig, MORSE_STOP_PENDING);
    morse_stop_and_empty_queue(rig);

    LOCK(1);

    if (!STATE(rig)->comm_state)
    {
        retcode = -RIG_EINVAL;
    }
    else
    {
        retcode = caps->stop_morse ? morse_stop_backend(rig, vfo) : -RIG_ENAVAIL;
    }

    morse_stop_end(rig);
    LOCK(0);
    RETURNFUNC(retcode);
}

/* Sleeps up to ms without holding the API lock, aborting early on close. */
static int wait_morse_sleep(RIG *rig, int ms)
{
    int elapsed;

    for (elapsed = 0; elapsed < ms; elapsed += 10)
    {
        if (!__atomic_load_n(&STATE(rig)->comm_state, __ATOMIC_ACQUIRE)
                || morse_is_closing(rig))
        {
            return -RIG_EINVAL;
        }

        hl_usleep(10 * 1000);
    }

    if (!__atomic_load_n(&STATE(rig)->comm_state, __ATOMIC_ACQUIRE)
            || morse_is_closing(rig))
    {
        return -RIG_EINVAL;
    }

    return RIG_OK;
}

/*
 * Polls PTT once under the API lock.  When targeting an alternate VFO on a
 * rig without RIG_TARGETABLE_PTT, switches to that VFO and restores the
 * previous VFO inside the same lock hold so competing commands never observe
 * the rig left on the wrong VFO.
 */
static int wait_morse_poll_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    const struct rig_caps *caps = rig->caps;
    vfo_t curr_vfo;
    int need_switch;
    int retcode;

    LOCK(1);

    if (!__atomic_load_n(&STATE(rig)->comm_state, __ATOMIC_ACQUIRE)
            || morse_is_closing(rig))
    {
        LOCK(0);
        return -RIG_EINVAL;
    }

    curr_vfo = rig_get_current_vfo_state(rig);
    need_switch = !(caps->targetable_vfo & RIG_TARGETABLE_PTT)
                  && vfo != RIG_VFO_CURR
                  && vfo != curr_vfo;

    if (need_switch)
    {
        if (!caps->set_vfo)
        {
            LOCK(0);
            return -RIG_ENAVAIL;
        }

        HAMLIB_TRACE;
        retcode = caps->set_vfo(rig, vfo);

        if (retcode != RIG_OK)
        {
            LOCK(0);
            return retcode;
        }
    }

    rig_invalidate_cache_ptt(rig);
    HAMLIB_TRACE;
    retcode = rig_get_ptt(rig, need_switch ? RIG_VFO_CURR : vfo, ptt);

    if (need_switch)
    {
        int rc2;

        /* try and revert even if we had an error above */
        HAMLIB_TRACE;
        rc2 = caps->set_vfo(rig, curr_vfo);

        if (RIG_OK == retcode)
        {
            /* Return the first error code */
            retcode = rc2;
        }
    }

    LOCK(0);
    return retcode;
}

/*
 * wait_morse_ptt
 * generic routine to wait for ptt=0
 * should work on any full break-in CW morse send
 * Assumes rig!=NULL
 */
static int wait_morse_ptt(RIG *rig, vfo_t vfo)
{
    ptt_t pttStatus = RIG_PTT_OFF;
    int loops = 0;

    ENTERFUNC;

    /* Give a little time for CW to start PTT without holding the API lock. */
    if (wait_morse_sleep(rig, 200) != RIG_OK)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    for (;;)
    {
        int retval;

        rig_debug(RIG_DEBUG_TRACE, "%s: loop#%d until ptt=0, ptt=%d\n", __func__, loops,
                  pttStatus);
        retval = wait_morse_poll_ptt(rig, vfo, &pttStatus);

        if (retval != RIG_OK)
        {
            RETURNFUNC(retval);
        }

        if (pttStatus != RIG_PTT_ON || loops >= 600)
        {
            break;
        }

        /* Release the API lock between polls so competing calls can run. */
        if (wait_morse_sleep(rig, 50) != RIG_OK)
        {
            RETURNFUNC(-RIG_EINVAL);
        }

        ++loops;
    }

    RETURNFUNC(RIG_OK);
}

/**
 * \brief wait morse code
 * \param rig   The rig handle
 * \param vfo   The target VFO
 *
 *  waits for the end of the morse message to be sent.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int HAMLIB_API rig_wait_morse(RIG *rig, vfo_t vfo)
{
    const struct rig_caps *caps;
    int retcode;

    if (CHECK_RIG_ARG(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    LOCK(1);

    if (!__atomic_load_n(&STATE(rig)->comm_state, __ATOMIC_ACQUIRE)
            || morse_is_closing(rig))
    {
        LOCK(0);
        RETURNFUNC(-RIG_EINVAL);
    }

    if (!(caps->targetable_vfo & RIG_TARGETABLE_PTT)
            && vfo != RIG_VFO_CURR
            && vfo != rig_get_current_vfo_state(rig)
            && !caps->set_vfo)
    {
        LOCK(0);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    LOCK(0);

    retcode = wait_morse_ptt(rig, vfo);
    RETURNFUNC(retcode);
}


/**
 * \brief send voice memory content
 * \param rig   The rig handle
 * \param vfo   The target VFO
 * \param ch    Voice memory number to be sent
 *
 *  Sends voice memory content.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */

int HAMLIB_API rig_send_voice_mem(RIG *rig, vfo_t vfo, int ch)
{
    const struct rig_caps *caps;
    int retcode;
    struct rig_vfo_scope scope;

    if CHECK_RIG_ARG(rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->send_voice_mem == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (rig_vfo_is_current(rig, vfo))
    {
        retcode = caps->send_voice_mem(rig, vfo, ch);
        RETURNFUNC(retcode);
    }

    retcode = prepare_vfo(rig, vfo, &scope);

    if (RIG_OK == retcode)
    {
        retcode = caps->send_voice_mem(rig, vfo, ch);
        scope.message_accepted = retcode == RIG_OK && ch != 0;
        retcode = finish_vfo(rig, &scope, retcode);
    }

    RETURNFUNC(retcode);
}

/**
 * \brief stop sending voice memory
 * \param rig   The rig handle
 * \param vfo   The target VFO
 *
 *  Stops sending voice memory content.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */

int HAMLIB_API rig_stop_voice_mem(RIG *rig, vfo_t vfo)
{
    const struct rig_caps *caps;
    int retcode;

    if CHECK_RIG_ARG(rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    caps = rig->caps;

    if (caps->stop_voice_mem == NULL)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    retcode = caps->stop_voice_mem(rig, vfo);
    RETURNFUNC(retcode);
}


/**
 * \brief find the freq_range of freq/mode
 * \param range_list    The range list to search from
 * \param freq  The frequency that will be part of this range
 * \param mode  The mode that will be part of this range
 *
 *  Returns a pointer to the #freq_range_t including \a freq and \a mode.
 *  Works for rx and tx range list as well.
 *
 * \return the location of the #freq_range_t if found,
 * otherwise NULL if not found or if \a range_list is invalid.
 *
 */
const freq_range_t *HAMLIB_API rig_get_range(const freq_range_t *range_list,
        freq_t freq,
        rmode_t mode)
{
    if (range_list == NULL)
    {
        return (NULL);
    }

    for (int i = 0; i < HAMLIB_FRQRANGESIZ; i++)
    {
        if (range_list[i].startf == 0 && range_list[i].endf == 0)
        {
            return (NULL);
        }

        if (freq >= range_list[i].startf && freq <= range_list[i].endf &&
                (range_list[i].modes & mode))
        {
            const freq_range_t *f = &range_list[i];
            return (f);
        }
    }

    return (NULL);
}

/**
 * \brief set the vfo option for rigctld
 * \param status 1=On, 0=Off
 *
 *  Returns RIG_OK or -RIG_EPROTO;
 *
 */
int HAMLIB_API rig_set_vfo_opt(RIG *rig, int status)
{
    int retcode;

    if CHECK_RIG_ARG(rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;
    ELAPSED1;

    // Only netrigctl has this function
    // We allow the status to be set for rigctl use
    if (rig->caps->set_vfo_opt == NULL)
    {
        ELAPSED2;
        STATE(rig)->vfo_opt = status;
        //RETURNFUNC(-RIG_ENAVAIL);
        RETURNFUNC(RIG_OK);
    }

    retcode = rig->caps->set_vfo_opt(rig, status);
    ELAPSED2;
    RETURNFUNC(retcode);
}

/**
 * \brief get general information from the radio
 * \param rig   The rig handle
 *
 * Retrieves some general information from the radio.
 * This can include firmware revision, exact model name, or just nothing.
 *
 * \return a pointer to memory containing the ASCIIZ string
 * if the operation has been successful, otherwise NULL if an error occurred
 * or if get_info is not part of the capabilities.
 */
const char *HAMLIB_API rig_get_info(RIG *rig)
{
    if (CHECK_RIG_ARG(rig))
    {
        return (NULL);
    }

    if (rig->caps->get_info == NULL)
    {
        return (NULL);
    }

    HAMLIB_TRACE;
    return (rig->caps->get_info(rig));
}


#if 0
static void make_crc_table(unsigned long crcTable[])
{
    unsigned long POLYNOMIAL = 0xEDB88320;
    unsigned char b = 0;

    // Start with the data byte
    unsigned long remainder = b;

    unsigned long bit;

    for (bit = 8; bit > 0; --bit)
    {
        if (remainder & 1)
        {
            remainder = (remainder >> 1) ^ POLYNOMIAL;
        }
        else
        {
            remainder = (remainder >> 1);
        }
    }

    crcTable[(size_t)b] = remainder;
}

static unsigned long crcTable[256];

static unsigned long gen_crc(unsigned char *p, size_t n)
{
    unsigned long crc = 0xfffffffful;

    if (crcTable[0] == 0) { make_crc_table(crcTable); }

    for (size_t i = 0; i < n; i++)
    {
        crc = crcTable[*p++ ^ (crc & 0xff)] ^ (crc >> 8);
    }

    return ((~crc) & 0xffffffff);
}
#endif

static int poll_vfo(RIG *rig, vfo_t requested, bool include_other,
                    struct rig_passive_status *status);

/**
 * \brief get freq/mode/width for requested VFO
 * \param rig   The rig handle
 *
 * \returns a string for all known VFOs plus rig split status and satellite mode status
 */
int HAMLIB_API rig_get_rig_info(RIG *rig, char *response, int max_response_len)
{
    vfo_t vfoA, vfoB;
    freq_t freqA, freqB;
    rmode_t modeA, modeB;
    char *modeAstr, *modeBstr;
    pbwidth_t widthA, widthB;
    split_t split;
    int satmode;
    int ret;
    int rxa, txa, rxb, txb;

    if (CHECK_RIG_ARG(rig) || !response)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    response[0] = 0;
    ELAPSED1;
    ENTERFUNC2;

    struct rig_passive_status status = { 0 };
    bool independent = rig_has_independent_main_sub_vfos(rig);
    vfoA = independent ? RIG_VFO_CURR : vfo_fixup_current(rig, RIG_VFO_A);
    vfoB = independent ? RIG_VFO_OTHER : vfo_fixup_current(rig, RIG_VFO_B);

    if (independent)
    {
        ret = poll_vfo(rig, vfoA, true, &status);
        freqA = status.freq;
        modeA = status.mode;
        widthA = status.width;
        split = status.split;
        satmode = status.satmode;
    }
    else
    {
        ret = rig_get_vfo_info(rig, vfoA, &freqA, &modeA, &widthA, &split, &satmode);
    }

    if (ret != RIG_OK)
    {
        ELAPSED2;
        RETURNFUNC2(ret);
    }

    // we need both vfo and mode targetable to avoid vfo swapping
    if (independent)
    {
        freqB = status.other_freq;

        if (freqB)
        {
            freqB = compensate_frequency(STATE(rig), freqB) + STATE(rig)->lo_freq;
        }

        modeB = status.other_mode;
        widthB = status.other_width;
    }
    else if ((rig->caps->targetable_vfo & RIG_TARGETABLE_FREQ)
            && (rig->caps->targetable_vfo & RIG_TARGETABLE_MODE))
    {
        ret = rig_get_vfo_info(rig, vfoB, &freqB, &modeB, &widthB, &split, &satmode);

        if (ret != RIG_OK)
        {
            ELAPSED2;
            RETURNFUNC2(ret);
        }
    }
    else
    {
        // we'll use cached info instead of doing the vfo swapping
        int cache_ms_freq, cache_ms_mode, cache_ms_width;
        rig_get_cache(rig, vfoB, &freqB, &cache_ms_freq, &modeB, &cache_ms_mode,
                      &widthB,
                      &cache_ms_width);
    }

    modeAstr = (char *)rig_strrmode(modeA);
    modeBstr = (char *)rig_strrmode(modeB);

    if (modeAstr[0] == 0) { modeAstr = "None"; }

    if (modeBstr[0] == 0) { modeBstr = "None"; }

    rxa = independent ? status.rx == vfoA : 1;
    txa = independent ? status.tx == vfoA : split == 0;
    rxb = independent ? status.rx == vfoB : 0;
    txb = independent ? status.tx == vfoB : split == 1;
    SNPRINTF(response, max_response_len - strlen("CRC=0x00000000\n"),
             "VFO=%s Freq=%.0f Mode=%s Width=%d RX=%d TX=%d\nVFO=%s Freq=%.0f Mode=%s Width=%d RX=%d TX=%d\nSplit=%d SatMode=%d\nRig=%s\nApp=%s\nVersion=20241103 1.1.0\nModel=%u\n",
             rig_strvfo(vfoA), freqA, modeAstr, (int)widthA, rxa, txa, rig_strvfo(vfoB),
             freqB, modeBstr, (int)widthB, rxb, txb, split, satmode, rig->caps->model_name,
             STATE(rig)->client_version, rig->caps->rig_model);
    unsigned long crc = CRC32_function((unsigned char *)response, strlen(response));
    char tmpstr[32];
    SNPRINTF(tmpstr, sizeof(tmpstr), "CRC=0x%08lx\n", crc);
    strcat(response, tmpstr);


    if (strlen(response) >= max_response_len - 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d): response len exceeded max %d chars\n",
                  __FILE__, __LINE__, max_response_len);
        ELAPSED2;
        RETURNFUNC2(-RIG_EINTERNAL);
    }

    ELAPSED2;
    RETURNFUNC2(RIG_OK);
}

struct pending_poll
{
    vfo_t target;
    bool freq, mode;
    bool changed;
};

/* A letter change or band exchange need not change the receiver. Bracket
 * frequency with mode and width so tuning alone does not spoil the poll. */
static int read_current_poll(RIG *rig, struct rig_passive_status *status,
                             struct pending_poll *pending, bool allow_missing_mode)
{
    int ret = read_vfo_mode(rig, RIG_VFO_CURR, &status->mode, &status->width,
                            &pending->mode);

    if (ret != RIG_OK)
    {
        if (!allow_missing_mode) { return ret; }

        status->mode = RIG_MODE_NONE;
        status->width = 0;
    }

    if (!pending->mode)
    {
        ret = read_vfo_frequency(rig, RIG_VFO_CURR, &status->freq, &pending->freq,
                                 __func__);

        /* Never attach a fresh field to a different cached observation. */
        pending->changed = pending->freq && status->mode != RIG_MODE_NONE;
        return ret;
    }

    /* Dial broadcasts can refill the cache during the first mode query.
     * Keep both remaining reads live even when the cache never expires. */
    ret = rig->caps->get_freq(rig, RIG_VFO_CURR, &status->freq);

    if (ret != RIG_OK) { return ret; }

    pending->freq = true;
    rmode_t mode;
    pbwidth_t width;
    ret = rig->caps->get_mode(rig, RIG_VFO_CURR, &mode, &width);

    if (ret != RIG_OK) { return ret; }

    pending->changed = mode != status->mode || width != status->width;
    return RIG_OK;
}

static int read_poll_fields(RIG *rig, vfo_t requested,
                            struct rig_passive_status *status,
                            struct pending_poll *pending, bool allow_missing_mode)
{
    struct rig_cache_routing_snapshot routing;
    bool independent = rig_has_independent_main_sub_vfos(rig);
    freq_t *freq = &status->freq;
    rmode_t *mode = &status->mode;
    pbwidth_t *width = &status->width;
    int retval;

    rig_get_cache_routing_snapshot(rig, &routing);
    vfo_t vfo = vfo_fixup_from_snapshot(rig, requested, routing.split,
                                        &routing, __func__, __LINE__);

    if (pending) { pending->target = vfo; }

    if (pending && vfo == RIG_VFO_CURR)
    {
        return read_current_poll(rig, status, pending, allow_missing_mode);
    }

    if (rig->caps->rig_model == RIG_MODEL_ID5100
            && (routing.current_vfo == RIG_VFO_CURR || routing.current_vfo == RIG_VFO_NONE)
            && vfo != RIG_VFO_CURR)
    {
        return -RIG_ENTARGET;
    }

    bool current = vfo == RIG_VFO_CURR || vfo == routing.current_vfo;
    unsigned int targetable = rig->caps->targetable_vfo & STATE(rig)->targetable_vfo;

    /* Satellite mode disables relative commands. The backend can still
     * read the active receiver and decline the other without switching. */
    if (independent && routing.satmode
            && (vfo == RIG_VFO_MAIN || vfo == RIG_VFO_SUB
                || vfo == RIG_VFO_A || vfo == RIG_VFO_B))
    {
        targetable = rig->caps->targetable_vfo;
    }

    if ((rig->caps->rig_model == RIG_MODEL_NETRIGCTL && !STATE(rig)->vfo_opt)
            || (RIG_BACKEND_NUM(rig->caps->rig_model) == RIG_ICOM
                && !independent
                && VFO_HAS_MAIN_SUB_A_B_ONLY
                && (vfo == RIG_VFO_SUB || vfo == RIG_VFO_SUB_A
                    || vfo == RIG_VFO_SUB_B)))
    {
        targetable = 0;
    }

    bool get_freq = current || (targetable & RIG_TARGETABLE_FREQ);
    bool get_mode = current || (targetable & RIG_TARGETABLE_MODE);
    int freq_ms, mode_ms, width_ms;
    *freq = 0;
    *mode = RIG_MODE_NONE;
    *width = 0;
    int cache_status = rig_get_cache(rig, vfo, freq, &freq_ms, mode, &mode_ms,
                                     width, &width_ms);

    if (cache_status != RIG_OK && (!get_freq || !get_mode))
    {
        return cache_status;
    }

    freq_t cached_freq = *freq;
    rmode_t cached_mode = *mode;
    pbwidth_t cached_width = *width;

    if (get_freq)
    {
        retval = read_vfo_frequency(rig, vfo, freq,
                                    pending ? &pending->freq : NULL, __func__);

        if (retval == -RIG_ENTARGET)
        {
            *freq = cached_freq;
            retval = cache_status;
        }

        if (retval != RIG_OK) { return retval; }
    }

    if (get_mode)
    {
        retval = read_vfo_mode(rig, vfo, mode, width,
                               pending ? &pending->mode : NULL);

        if (retval == -RIG_ENTARGET)
        {
            *mode = cached_mode;
            *width = cached_width;
            retval = cache_status;
        }

        if (retval != RIG_OK && allow_missing_mode)
        {
            *mode = RIG_MODE_NONE;
            *width = 0;
            return RIG_OK;
        }

        if (retval != RIG_OK) { return retval; }
    }

    return RIG_OK;
}

static vfo_t poll_target(vfo_t requested, const struct rig_passive_status *status)
{
    if (requested != RIG_VFO_A && requested != RIG_VFO_B) { return requested; }

    bool a = requested == RIG_VFO_A;

    if (status->satmode) { return a ? RIG_VFO_MAIN : RIG_VFO_SUB; }

    if (status->active == RIG_VFO_MAIN)
    {
        return a ? RIG_VFO_MAIN_A : RIG_VFO_MAIN_B;
    }

    if (status->active == RIG_VFO_SUB) { return a ? RIG_VFO_SUB_A : RIG_VFO_SUB_B; }

    return RIG_VFO_NONE;
}

/* The API mutex excludes other callers, but the panel can change the
 * receiver or satellite mode between any two reads. Only publish fields
 * from an attempt whose routing still agrees at the end. */
static int poll_independent_vfos(RIG *rig, vfo_t requested, bool include_other,
                                 struct rig_passive_status *status)
{
    rig_passive_status_t observe = rig->private_addr->passive_status;

    for (int attempt = 0; attempt < 2; attempt++)
    {
        struct pending_poll pending = { 0 };
        *status = (struct rig_passive_status) { 0 };
        int routing = observe(rig, status, include_other);

        if (routing != RIG_OK && !include_other) { return routing; }

        if (requested == RIG_VFO_CURR)
        {
            rig_prepare_current_poll(rig, status->active, include_other || attempt);
        }

        vfo_t target = poll_target(requested, status);

        if (target == RIG_VFO_NONE && requested != RIG_VFO_NONE) { return -RIG_ENAVAIL; }

        int ret = read_poll_fields(rig, target, status, &pending, include_other);

        /* A target that became invalid may be the first evidence of a
         * transition. Never replay an unrelated transport or framing error. */
        if (ret != RIG_OK && ret != -RIG_EINVAL && ret != -RIG_ERJCTED
                && ret != -RIG_ENAVAIL) { return ret; }

        /* A partial summary can report the display without identifying
         * its receiver. Do not let that sample seed the current cache. */
        if (pending.changed) { continue; }

        if (!status->active)
        {
            if (pending.freq)
            {
                status->freq = compensate_frequency(STATE(rig), status->freq)
                               + STATE(rig)->lo_freq;
            }

            return ret;
        }

        if (morse_busy_load(STATE(rig))) { return -RIG_ENAVAIL; }

        if (status->satmode != rig_get_cache_satmode(rig)) { continue; }

        struct rig_passive_status end = { 0 };

        bool verify_other = include_other && routing == RIG_OK
                            && (status->other_freq || status->other_mode);
        int check = observe(rig, &end, verify_other);

        if (check != RIG_OK) { return check; }

        if (status->satmode != end.satmode || status->active != end.active
                || status->split != end.split) { continue; }

        if (verify_other && (status->other_freq != end.other_freq
                             || status->other_mode != end.other_mode
                             || status->other_width != end.other_width)) { continue; }

        if (ret != RIG_OK) { return ret; }

        if (pending.freq)
        {
            publish_frequency(rig, pending.target, &status->freq, RIG_OK);
        }

        if (pending.mode)
        {
            publish_mode(rig, pending.target, status->mode, &status->width);
        }

        if (pending.target == RIG_VFO_CURR && routing == RIG_OK
                && status->mode != RIG_MODE_NONE)
        {
            rig_set_cached_status(rig, status, include_other);
        }

        return RIG_OK;
    }

    return -RIG_EPROTO;
}

static int poll_vfo(RIG *rig, vfo_t requested, bool include_other,
                    struct rig_passive_status *status)
{
    int ret = RIG_OK;
    LOCK(1);
    ++rig->private_addr->passive_vfo_poll;

    if (include_other && rig_get_cached_status(rig, status)) { goto done; }

    if (rig->private_addr->passive_status && !morse_busy_load(STATE(rig)))
    {
        ret = poll_independent_vfos(rig, requested, include_other, status);
    }
    else
    {
        ret = read_poll_fields(rig, requested, status, NULL, include_other);

        if (ret == RIG_OK && !include_other)
        {
            vfo_t tx_vfo;
            ret = rig_get_split_vfo(rig, RIG_VFO_CURR, &status->split, &tx_vfo);
            status->satmode = rig_get_cache_satmode(rig);
        }
    }

done:
    --rig->private_addr->passive_vfo_poll;
    LOCK(0);
    return ret;
}

/**
 * \brief get freq/mode/width for requested VFO
 * \param rig   The rig handle
 * \param vfo   The VFO to get
 * \param *freq frequency answer
 * \param *mode mode answer
 * \param *width bandwidth answer
 *
 *  Poll the requested VFO without selecting it. For an inactive VFO,
 *  fields the backend cannot query directly come from that VFO's cache.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case use rigerror(return)
 * for error message).
 *
 */
int HAMLIB_API rig_get_vfo_info(RIG *rig, vfo_t vfo, freq_t *freq,
                                rmode_t *mode, pbwidth_t *width, split_t *split, int *satmode)
{
    if (CHECK_RIG_ARG(rig) || !freq || !mode || !width || !split || !satmode)
    {
        return -RIG_EINVAL;
    }

    ELAPSED1;
    ENTERFUNC;
    struct rig_passive_status status = { 0 };
    int retval = poll_vfo(rig, vfo, false, &status);

    if (retval == RIG_OK)
    {
        *freq = status.freq;
        *mode = status.mode;
        *width = status.width;
        *split = status.split;
        *satmode = status.satmode;
    }

    ELAPSED2;
    RETURNFUNC(retval);
}

/**
 * \brief get list of available vfos
 * \param rig   The rig handle
 * \param buf   char buffer to hold result
 * \param buflen   max length of char buffer
 *
 * Retrieves all usable vfo entries for the rig
 *
 * \return a pointer to a string, e.g. "VFOA VFOB Mem"
 * if the operation has been successful, otherwise NULL if an error occurred
 */
int HAMLIB_API rig_get_vfo_list(RIG *rig, char *buf, int buflen)
{
    if (CHECK_RIG_CAPS(rig))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    rig_sprintf_vfo(buf, buflen - 1, STATE(rig)->vfo_list);

    RETURNFUNC(RIG_OK);
}

/**
 * \brief set the rig's clock
 *
 */
int HAMLIB_API rig_set_clock(RIG *rig, int year, int month, int day, int hour,
                             int min, int sec, double msec, int utc_offset)
{
    ENTERFUNC2;

    if (rig->caps->set_clock == NULL)
    {
        return -RIG_ENIMPL;
    }

    RETURNFUNC2(rig->caps->set_clock(rig, year, month, day, hour, min, sec,
                                     msec, utc_offset));
}

/**
 * \brief get the rig's clock
 *
 */
int HAMLIB_API rig_get_clock(RIG *rig, int *year, int *month, int *day,
                             int *hour,
                             int *min, int *sec, double *msec, int *utc_offset)
{
    int retval;

    if (rig->caps->get_clock == NULL)
    {
        return -RIG_ENIMPL;
    }

    ENTERFUNC2;
    retval = rig->caps->get_clock(rig, year, month, day, hour, min, sec,
                                  msec, utc_offset);
    RETURNFUNC2(retval);
}

/**
 * \brief get the Hamlib license
 *
 */
const char *HAMLIB_API rig_license()
{
    return hamlib_license;
}


/**
 * \brief get the Hamlib version
 *
 */
const char *HAMLIB_API rig_version()
{
    return hamlib_version2;
}


/**
 * \brief get the Hamlib copyright
 *
 */
const char *HAMLIB_API rig_copyright()
{
    return hamlib_copyright2;
}

/**
 * \brief get a cookie to grab rig control
 * \param rig   Not used
 * \param cookie_cmd The command to execute on \a cookie.
 * \param cookie     The cookie to operate on, cannot be NULL or RIG_EINVAL will be returned.
 * \param cookie_len The length of the cookie, must be #HAMLIB_COOKIE_SIZE or larger.
 *
 * #RIG_COOKIE_GET will set \a cookie with a cookie.
 * #RIG_COOKIE_RENEW will update the timeout with 1 second.
 * #RIG_COOKIE_RELEASE will release the cookie and allow a new one to be grabbed.
 *
 * Cookies should only be used when needed to keep commands sequenced correctly
 * For example, when setting both VFOA and VFOB frequency and mode
 * Example to wait for cookie, do rig commands, and release
 * \code
 *  while((rig_cookie(NULL, RIG_COOKIE_GET, cookie, sizeof(cookie))) != RIG_OK)
 *      hl_usleep(10*1000);
 *
 *  //Pseudo code
 *  set_freq A;set mode A;set freq B;set modeB;
 *
 *  rig_cookie(NULL, RIG_COOKIE_RELEASE, cookie, sizeof(cookie)));
 * \endcode
 */
int HAMLIB_API rig_cookie(RIG *rig, enum cookie_e cookie_cmd, char *cookie,
                          int cookie_len)
{
    // only 1 client can have the cookie so these can be static
    // this should also prevent problems with DLLs & shared libraries
    // the debug_msg is another non-thread-safe which this will help fix
    static char
    cookie_save[HAMLIB_COOKIE_SIZE];  // only one client can have the cookie
    static double time_last_used;
    struct timespec tp;
    int ret;
    MUTEX(mutex_rig_cookie);

    /* This is not needed for RIG_COOKIE_RELEASE but keep it simple. */
    if (cookie_len < HAMLIB_COOKIE_SIZE)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d): cookie_len < %d\n",
                  __FILE__, __LINE__, HAMLIB_COOKIE_SIZE);
        return -RIG_EINVAL;
    }

    if (!cookie)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d): cookie == NULL\n",
                  __FILE__, __LINE__);
        return -RIG_EINVAL; // nothing to do
    }

    /* Accessing cookie_save and time_last_used must be done with lock held.
     * So keep code simple and lock it during the whole operation. */
    MUTEX_LOCK(mutex_rig_cookie);

    switch (cookie_cmd)
    {
    case RIG_COOKIE_RELEASE:
        if (cookie_save[0] != 0
                && strcmp(cookie, cookie_save) == 0) // matching cookie so we'll clear it
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): %s cookie released\n",
                      __FILE__, __LINE__, cookie_save);
            memset(cookie_save, 0, sizeof(cookie_save));
            ret = RIG_OK;
        }
        else // not the right cookie!!
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s(%d): %s can't release cookie as cookie %s is active\n", __FILE__, __LINE__,
                      cookie, cookie_save);
            ret = -RIG_BUSBUSY;
        }

        break;

    case RIG_COOKIE_RENEW:
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): %s comparing renew request to %s==%d\n",
                  __FILE__, __LINE__, cookie, cookie_save, strcmp(cookie, cookie_save));

        if (cookie_save[0] != 0
                && strcmp(cookie, cookie_save) == 0) // matching cookie so we'll renew it
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d) %s renew request granted\n", __FILE__,
                      __LINE__, cookie);
            clock_gettime(CLOCK_REALTIME, &tp);
            time_last_used = tp.tv_sec + tp.tv_nsec / 1e9;
            ret = RIG_OK;
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s(%d): %s renew request refused %s is active\n",
                      __FILE__, __LINE__, cookie, cookie_save);
            ret = -RIG_EINVAL; // wrong cookie
        }

        break;

    case RIG_COOKIE_GET:

        // the way we expire cookies is if somebody else asks for one and the last renewal is > 1 second ago
        // a polite client will have released the cookie
        // we are just allow for a crashed client that fails to release:q

        clock_gettime(CLOCK_REALTIME, &tp);
        double time_curr = tp.tv_sec + tp.tv_nsec / 1e9;

        if (cookie_save[0] != 0 && (strcmp(cookie_save, cookie) == 0)
                && (time_curr - time_last_used < 1))  // then we will deny the request
        {
            rig_debug(RIG_DEBUG_ERR, "%s(%d): %s cookie is in use\n", __FILE__, __LINE__,
                      cookie_save);
            ret = -RIG_BUSBUSY;
        }
        else
        {
            if (cookie_save[0] != 0)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s(%d): %s cookie has expired after %.3f seconds....overriding with new cookie\n",
                          __FILE__, __LINE__, cookie_save, time_curr - time_last_used);
            }

            date_strget(cookie, cookie_len, 0);
            size_t len = strlen(cookie);
            // add on our random number to ensure uniqueness
            // The cookie should never be longer than HAMLIB_COOKIE_SIZE
            SNPRINTF(cookie + len, HAMLIB_COOKIE_SIZE - len, " %d\n", rand());
            strcpy(cookie_save, cookie);
            time_last_used = time_curr;
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): %s new cookie request granted\n",
                      __FILE__, __LINE__, cookie_save);
            ret = RIG_OK;
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s(%d): unknown cmd!!\n'", __FILE__, __LINE__);
        ret = -RIG_EPROTO;
        break;
    }

    MUTEX_UNLOCK(mutex_rig_cookie);
    return ret;
}

//TODO FIX THIS!!!! (presently unused)
#if 0
static pthread_mutex_t initializer = PTHREAD_MUTEX_INITIALIZER;

HAMLIB_EXPORT(void) sync_callback(int lock)
{
    pthread_mutex_t client_lock = initializer;

    if (lock)
    {
        pthread_mutex_lock(&client_lock);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock engaged\n", __func__);
    }
    else
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock disengaged\n", __func__);
        pthread_mutex_unlock(&client_lock);
    }

}
#endif

void rig_lock(RIG *rig, int lock)
{

    struct rig_state *rs = STATE(rig);

    struct rig_private *priv = rig->private_addr;

    if (lock)
    {
        pthread_mutex_lock(&rs->api_mutex);
        priv->api_lock_depth++;
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock engaged\n", __func__);
    }
    else
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock disengaged\n", __func__);

        if (priv->api_lock_depth > 0)
        {
            priv->api_lock_depth--;
        }

        pthread_mutex_unlock(&rs->api_mutex);
    }

}


/*! @} */


#define MAX_FRAME_LENGTH 1024

static int start_pthread(pthread_t *thread, void *(*routine)(void *), void *arg)
{
    return pthread_create(thread, NULL, routine, arg);
}

void rig_set_morse_close_drain(RIG *rig, int ms)
{
    rig->private_addr->morse_close_drain_ms = ms >= 0 ? ms
            : MORSE_CLOSE_DRAIN_MS;
}

int rig_async_data_handler_start(RIG *rig,
                                 hamlib_thread_start_t thread_start)
{
    struct rig_state *rs = STATE(rig);
    async_data_handler_priv_data *async_data_handler_priv;
    int status;

    ENTERFUNC;

    if (!rs->async_data_enabled)
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s: async data support disabled since async_data_enabled=%d\n", __func__,
                  rs->async_data_enabled);
        RETURNFUNC(RIG_OK);
    }

    /* A backend without read_frame_direct() takes the frames the rig sends on
     * its own itself (e.g. the Icom network session). */
    if (rig->caps->read_frame_direct == NULL)
    {
        RETURNFUNC(RIG_OK);
    }

    sleep(2);  // give other things a chance to finish opening up the rig

    status = port_prepare_async(RIGPORT(rig));

    if (status < 0)
    {
        RETURNFUNC(status);
    }

    rs->async_data_handler_priv_data = calloc(1,
                                       sizeof(async_data_handler_priv_data));

    if (rs->async_data_handler_priv_data == NULL)
    {
        port_cleanup_async(RIGPORT(rig));
        RETURNFUNC(-RIG_ENOMEM);
    }

    async_data_handler_priv = (async_data_handler_priv_data *)
                              rs->async_data_handler_priv_data;
    async_data_handler_priv->args.rig = rig;
    // Raised before the thread exists, so this write does not race the thread
    port_set_async_io(RIGPORT(rig), 1);
    async_handler_set_running(rs, 1);
    int err = thread_start(&async_data_handler_priv->thread_id,
                           async_data_handler, &async_data_handler_priv->args);

    if (err)
    {
        async_handler_set_running(rs, 0);
        free(rs->async_data_handler_priv_data);
        rs->async_data_handler_priv_data = NULL;
        port_cleanup_async(RIGPORT(rig));
        rig_debug(RIG_DEBUG_ERR, "%s: pthread_create error: %s\n", __func__,
                  strerror(err));
        RETURNFUNC(-RIG_EINTERNAL);
    }

    RETURNFUNC(RIG_OK);
}

int rig_morse_data_handler_start(RIG *rig,
                                 hamlib_thread_start_t thread_start)
{
    struct rig_state *rs = STATE(rig);
    struct rig_private *priv = rig->private_addr;
    morse_data_handler_priv_data *morse_data_handler_priv;
    FIFO_RIG *fifo;

    ENTERFUNC;

    rs->morse_data_handler_priv_data = calloc(1,
                                       sizeof(morse_data_handler_priv_data));

    if (rs->morse_data_handler_priv_data == NULL)
    {
        RETURNFUNC(-RIG_ENOMEM);
    }

    // Created here, not in the thread, as rig_open() may return before the thread runs
    fifo = calloc(1, sizeof(FIFO_RIG));

    if (fifo == NULL)
    {
        free(rs->morse_data_handler_priv_data);
        rs->morse_data_handler_priv_data = NULL;
        RETURNFUNC(-RIG_ENOMEM);
    }

    initFIFO(fifo);

    morse_data_handler_priv = (morse_data_handler_priv_data *)
                              rs->morse_data_handler_priv_data;
    morse_data_handler_priv->args.rig = rig;
    value_t keyspd;
    keyspd.i = 25; // default value if KEYSPD doesn't work
    rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, &keyspd);
    morse_data_handler_priv->keyspd = keyspd.i;
    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
              keyspd.i);

    pthread_mutex_lock(&priv->morse_fifo_mutex);

    if (rs->fifo_morse == NULL)
    {
        rs->fifo_morse = fifo;
        fifo = NULL;
    }
    else
    {
        resetFIFO(rs->fifo_morse);
    }

    priv->morse_fifo_accepting = 1;
    pthread_mutex_unlock(&priv->morse_fifo_mutex);

    if (fifo != NULL)
    {
        destroyFIFO(fifo);
        free(fifo);
    }

    morse_handler_set_running(rs, 1);
    int err = thread_start(&morse_data_handler_priv->thread_id,
                           morse_data_handler, &morse_data_handler_priv->args);

    if (err)
    {
        FIFO_RIG *old_fifo;

        morse_handler_set_running(rs, 0);
        pthread_mutex_lock(&priv->morse_fifo_mutex);
        priv->morse_fifo_accepting = 0;
        old_fifo = rs->fifo_morse;
        rs->fifo_morse = NULL;
        pthread_mutex_unlock(&priv->morse_fifo_mutex);

        if (old_fifo != NULL)
        {
            destroyFIFO(old_fifo);
            free(old_fifo);
        }

        free(rs->morse_data_handler_priv_data);
        rs->morse_data_handler_priv_data = NULL;
        rig_debug(RIG_DEBUG_ERR, "%s: pthread_create error: %s\n", __func__,
                  strerror(err));
        RETURNFUNC(-RIG_EINTERNAL);
    }

    RETURNFUNC(RIG_OK);
}


static int async_data_handler_stop(RIG *rig)
{
    struct rig_state *rs = STATE(rig);
    async_data_handler_priv_data *async_data_handler_priv;

    async_handler_set_running(rs, 0);

    async_data_handler_priv = (async_data_handler_priv_data *)
                              rs->async_data_handler_priv_data;

    if (async_data_handler_priv != NULL)
    {
        if (async_data_handler_priv->thread_id != 0)
        {
            // all cleanup is done in this function so we can kill thread
            // Windows was taking 30 seconds to stop without this
            pthread_cancel(async_data_handler_priv->thread_id);
            int err = pthread_join(async_data_handler_priv->thread_id, NULL);

            if (err)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: pthread_join error: %s\n", __func__,
                          strerror(err));
                // just ignore the error
            }

            async_data_handler_priv->thread_id = 0;
        }

        free(rs->async_data_handler_priv_data);
        rs->async_data_handler_priv_data = NULL;
    }

    /* Queued Morse can drain via direct I/O after the reader joins.
     * An in-flight command may still be using the reply pipes. */
    port_set_async_io(RIGPORT(rig), 0);

    return RIG_OK;
}

static int morse_data_handler_stop(RIG *rig)
{
    struct rig_state *rs = STATE(rig);
    struct rig_private *priv = rig->private_addr;
    morse_data_handler_priv_data *morse_data_handler_priv;
    FIFO_RIG *fifo;

    ENTERFUNC;

    pthread_mutex_lock(&priv->morse_fifo_mutex);
    __atomic_store_n(&priv->morse_closing, 1, __ATOMIC_RELEASE);
    priv->morse_fifo_accepting = 0;
    pthread_mutex_unlock(&priv->morse_fifo_mutex);

    morse_handler_set_running(rs, 0);

    morse_data_handler_priv = (morse_data_handler_priv_data *)
                              rs->morse_data_handler_priv_data;

    if (morse_data_handler_priv != NULL)
    {
        if (morse_data_handler_priv->thread_id != 0)
        {
            int drain_ms = rig->private_addr->morse_close_drain_ms;
            int waited;

            // The thread sends what the radio still accepts and exits;
            // the closer frees the queue only after join and under
            // morse_fifo_mutex.  It must not be cancelled: it may be inside
            // send_morse() holding the rig lock, which would then never be
            // released.  Text queued just before the close gets a bounded
            // time to reach the radio; after that the stop request makes a
            // backend that is waiting for the radio return instead, so the
            // join cannot hang on a radio that never takes more text.
            for (waited = 0; waited < drain_ms; waited += 10)
            {
                if (__atomic_load_n(&morse_data_handler_priv->exited,
                                    __ATOMIC_ACQUIRE))
                {
                    break;
                }

                hl_usleep(10 * 1000);
            }

            if (!__atomic_load_n(&morse_data_handler_priv->exited,
                                 __ATOMIC_ACQUIRE))
            {
                rig_debug(RIG_DEBUG_WARN,
                          "%s: queued Morse not sent within %d ms, giving up\n",
                          __func__, drain_ms);
                __atomic_store_n(&morse_data_handler_priv->give_up, 1,
                                 __ATOMIC_RELEASE);
                morse_stop_request(rig);
            }

            int err = pthread_join(morse_data_handler_priv->thread_id, NULL);

            if (err)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: pthread_join error: %s\n", __func__,
                          strerror(err));
                // just ignore the error
            }

            morse_data_handler_priv->thread_id = 0;
        }

        free(rs->morse_data_handler_priv_data);
        rs->morse_data_handler_priv_data = NULL;
    }

    pthread_mutex_lock(&priv->morse_fifo_mutex);
    fifo = rs->fifo_morse;
    rs->fifo_morse = NULL;
    pthread_mutex_unlock(&priv->morse_fifo_mutex);

    if (fifo != NULL)
    {
        destroyFIFO(fifo);
        free(fifo);
    }

    RETURNFUNC(RIG_OK);
}

static void *async_data_handler(void *arg)
{
    struct async_data_handler_args_s *args = (struct async_data_handler_args_s *)
        arg;
    RIG *rig = args->rig;
    unsigned char frame[MAX_FRAME_LENGTH];
    struct rig_state *rs = STATE(rig);
    async_data_handler_priv_data *priv = rs->async_data_handler_priv_data;

    /* First, as already this log line can reach an application's callback */
    pthread_mutex_lock(&async_reader_lock);
    priv->reader = pthread_self();
    priv->reader_known = 1;
    pthread_mutex_unlock(&async_reader_lock);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: Starting async data handler thread\n",
              __func__);

    // TODO: check how to enable "transceive" on recent Kenwood/Yaesu rigs
    // TODO: add initial support for async in Kenwood kenwood_transaction (+one) functions -> add transaction_active flag usage
    // TODO: add initial support for async in Yaesu newcat_get_cmd/set_cmd (+validate) functions -> add transaction_active flag usage

    while (async_handler_is_running(rs))
    {
        int frame_length;
        int async_frame;
        int result;

        result = rig->caps->read_frame_direct(rig, sizeof(frame), frame);

        if (result < 0)
        {
            // Timeouts occur always if there is nothing to receive, so they are not really errors in this case
            if (result != -RIG_ETIMEOUT)
            {
                if (rig_transaction_active(rs))
                {
                    unsigned char data = (unsigned char) result;
                    write_block_sync_error(RIGPORT(rig), &data, 1);
                }

                // TODO: error handling -> store errors in rig state -> to be exposed in async snapshot packets
                rig_debug(RIG_DEBUG_ERR, "%s: read_frame_direct() failed, result=%d\n",
                          __func__, result);
                hl_usleep(500 * 1000);
            }

            hl_usleep(20 * 1000);
            continue;
        }

        frame_length = result;

        async_frame = rig->caps->is_async_frame(rig, frame_length, frame);

        rig_debug(RIG_DEBUG_VERBOSE, "%s: received frame: len=%d async=%d\n", __func__,
                  frame_length, async_frame);

        if (async_frame)
        {
            result = rig->caps->process_async_frame(rig, frame_length, frame);

            if (result < 0)
            {
                // TODO: error handling -> store errors in rig state -> to be exposed in async snapshot packets
                rig_debug(RIG_DEBUG_ERR, "%s: process_async_frame() failed, result=%d\n",
                          __func__, result);
                continue;
            }
        }
        else
        {
            static int busy_retry = 2;
again:
            result = write_block_sync(RIGPORT(rig), frame, frame_length);

            if (result < 0)
            {
                // TODO: error handling? can writing to a pipe really fail in ways we can recover from?
                rig_debug(RIG_DEBUG_ERR, "%s: write_block_sync() failed, result=%d\n", __func__,
                          result);

                if (result == EBUSY && --busy_retry > 0) // we can try again
                {
                    hl_usleep(200 * 1000);
                    goto again;
                }

                continue;
            }
        }
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: Stopping async data handler thread\n",
              __func__);

    pthread_exit(NULL);
    return NULL;
}

static void *morse_data_handler(void *arg)
{
    struct morse_data_handler_args_s *args =
        (struct morse_data_handler_args_s *) arg;
    RIG *rig = args->rig;
    struct rig_state *rs = STATE(rig);
    morse_data_handler_priv_data *priv = rs->morse_data_handler_priv_data;
    int result;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: Starting morse data handler thread\n",
              __func__);

    char *c;
    int qsize = morse_chunk_size(rig);

    c = calloc(1, qsize + 1);

    while (!__atomic_load_n(&priv->give_up, __ATOMIC_ACQUIRE))
    {
        /* Read before the queue: text queued before rig_close() cleared
         * the flag is still taken, and then sent or dropped below. */
        int running = morse_handler_is_running(rs);
        int seq = 0;
        int n = morse_take_queued(rig, c, qsize, &seq);

        if (n == 0)
        {
            if (!running)
            {
                break;
            }

            hl_usleep(100 * 1000);
            continue;
        }

#if 0
// this does not work well at all -- rigs do not queue keyspd so any change is immediate
// don't know if we can ever implement this
        char *p;
        // if we have + or - we will adjust speed and send before/speed/after which hopefully works
        // I suspect some rigs will change speed immediately and not wait for queued character to flush
        morse_data_handler_priv_data *morse_data_handler_priv =
            (morse_data_handler_priv_data *) rs->morse_data_handler_priv_data;
        value_t keyspd;
        keyspd.i = morse_data_handler_priv->keyspd;
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
                  keyspd.i);

        if ((p = strchr(c, '+')) || (p = strchr(c, '-')))
        {
            HAMLIB_TRACE;
            char spdchg = *p;
            *p = 0;

            if (strlen(c) > 0) { rig->caps->send_morse(rig, RIG_VFO_CURR, c); }

            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
                      keyspd.i);
            keyspd.i += spdchg == '+' ? 5 : -5;
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
                      keyspd.i);

            while (p[1] == '+' || p[1] == '-')
            {
                HAMLIB_TRACE;
                keyspd.i += p[1] == '+' ? 5 : -5;
                rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
                          keyspd.i);
                p++;
            }

            p++;
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): keyspd=%d\n", __func__, __LINE__,
                      keyspd.i);
            rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD,  keyspd);
            morse_data_handler_priv->keyspd = keyspd.i;
            memmove(c, p, p - c + 1);
        }

#endif

        if (strlen(c) > 0)
        {
            int nloops = 10;

            morse_busy_store(rs, true);

            if (morse_send_lock(rig, seq) != RIG_OK)
            {
                morse_busy_store(rs, false);
                break;
            }

            /* A stop, or a close that gave up on the queue, may have
             * come while this text waited for the lock. */
            if (__atomic_load_n(&priv->give_up, __ATOMIC_ACQUIRE)
                    || rig_morse_abort_requested(rig))
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: dropped %d characters "
                          "taken before a stop\n", __func__, n);
            }
            else
            {
                do
                {
                    if (rig_has_independent_main_sub_vfos(rig))
                    {
                        result = check_live_morse_mode(rig);

                        if (result != RIG_OK || rig_morse_abort_requested(rig))
                        {
                            morse_empty_queue_unless_stopped(rig, seq);
                            break;
                        }
                    }

                    result = rig->caps->send_morse(rig, RIG_VFO_CURR, c);

                    if (result != RIG_OK)
                    {
                        rig_debug(RIG_DEBUG_ERR, "%s: error: %.23971s\n", __func__,
                                  rigerror(result));

                        /* A lost CI-V ACK can hide delivery of the entire
                         * chunk. Only a refusal permits another attempt. */
                        if (result == -RIG_EINVAL
                                || (rig_has_independent_main_sub_vfos(rig)
                                    && result != -RIG_ERJCTED))
                        {
                            // severe error -- so flush it and stop
                            morse_empty_queue_unless_stopped(rig, seq);
                            nloops = 0;
                        }

                        hl_usleep(100 * 1000);
                    }

                    //wait_morse_ptt(rig, RIG_VFO_CURR);

                }
                while (result != RIG_OK && !rig_morse_abort_requested(rig)
                       && --nloops > 0);
            }

            rig_lock(rig, 0);
            morse_busy_store(rs, false);

            if (nloops == 0)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: send_morse failed\n", __func__);
            }
        }

        hl_usleep(100 * 1000);
    }

    free(rs->fifo_morse);
    rs->fifo_morse = NULL;
    free(c);
    __atomic_store_n(&priv->exited, 1, __ATOMIC_RELEASE);

    pthread_exit(NULL);
    return NULL;             // May get a warning if pthread_exit() has [[noreturn]]
}


HAMLIB_EXPORT(int) rig_password(RIG *rig, const char *key1)
{
    int retval = -RIG_EPROTO;
    ENTERFUNC;

    if (rig->caps->password != NULL)
    {
        retval = rig->caps->password(rig, key1);
        //retval = RIG_OK;
    }

    RETURNFUNC(retval);
}

extern int read_icom_frame(hamlib_port_t *p, const unsigned char rxbuffer[],
                           size_t rxbuffer_len);


static int rig_send_raw_unlocked(RIG *rig, const unsigned char *send,
                                 int send_len, unsigned char *reply, int reply_len, unsigned char *term,
                                 int *write_result)
{
    int nbytes;
    int retval;
    hamlib_port_t *rp = RIGPORT(rig);
    int simulate = rig->caps->rig_model == RIG_MODEL_DUMMY ||
                   rig->caps->rig_model == RIG_MODEL_NONE ||
                   rp->rig == RIG_PORT_NONE;
    ENTERFUNC;

    ELAPSED1;

    if (reply != NULL && reply_len < 1)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: writing %d bytes\n", __func__, send_len);

    set_transaction_active(rig);

    if (simulate)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: simulating write for model %s\n",
                    __func__, rig->caps->model_name);
        retval = RIG_OK;
    }
    else
    {
        retval = write_block(rp, send, send_len);
        *write_result = retval;

        if (retval < 0)
        {
            // TODO: error handling? can writing to a pipe really fail in ways we can recover from?
            rig_debug(RIG_DEBUG_ERR, "%s: write_block_sync() failed, result=%d\n", __func__,
                      retval);
        }
    }

    if (reply)
    {
        unsigned char stack_buf[200];
        unsigned char *buf = stack_buf;
        /* Detect terminated replies that fill the caller's buffer. */
        size_t buf_len = (size_t)reply_len + 1;
        int buffer_allocated = 0;

        if (buf_len > sizeof(stack_buf))
        {
            buf = malloc(buf_len);

            if (buf == NULL)
            {
                rig_flush_force(rp, 1);
                set_transaction_inactive(rig);
                ELAPSED2;
                RETURNFUNC(-RIG_ENOMEM);
            }

            buffer_allocated = 1;
        }

        if (simulate)
        {
            // Simulate a response by copying the command
            rig_debug(RIG_DEBUG_VERBOSE, "%s: simulating response for model %s\n",
                      __func__, rig->caps->model_name);

            nbytes = send_len < reply_len ? send_len : reply_len;
            for (int i = 0; i < nbytes; i++)
            {
                buf[i] = send[i];
                if (term && memchr(term, send[i], 1)) {
                    nbytes = i + 1;
                    break;
                }
            }
        }
        else
        {
            if (term == NULL)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: reading binary frame\n", __func__);
                retval = read_string(rp, buf, reply_len, NULL, 0, 0, 1);
            }
            else if (*term == 0xfd) // then we want an Icom frame
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: reading icom frame\n", __func__);
                /* all of the scratch buffer, so a frame too long for reply
                 * is read to its end if it has at most 199 bytes */
                retval = read_icom_frame(rp, buf,
                                         buffer_allocated ? buf_len : sizeof(stack_buf));
            }
            else // we'll assume the provided terminator works
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: reading frame terminated by 0x%x\n", __func__,
                          *term);
                retval = read_string(rp, buf, buf_len, (const char *)term,
                                     1, 0, 1);
            }

            if (retval < RIG_OK)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: read_string, result=%d\n", __func__, retval);
                rig_flush_force(rp, 1);
                set_transaction_inactive(rig);

                if (buffer_allocated) { free(buf); }
                ELAPSED2;
                RETURNFUNC(retval);
            }

            nbytes = retval;

            if (nbytes >= reply_len)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: reply_len(%d) less than reply from rig(%d)\n",
                          __func__, reply_len, nbytes);
                rig_flush_force(rp, 1);
                set_transaction_inactive(rig);

                if (buffer_allocated) { free(buf); }
                ELAPSED2;
                RETURNFUNC(-RIG_EINVAL);
            }
        }

        memcpy(reply, buf, nbytes);

        if (buffer_allocated) { free(buf); }
    }
    else
    {
        rig_flush_force(rp, 1);
        set_transaction_inactive(rig);
        ELAPSED2;
        RETURNFUNC(retval);
    }

    rig_flush_force(rp, 1);
    set_transaction_inactive(rig);

    ELAPSED2;

    RETURNFUNC(nbytes >= 0 ? nbytes : -RIG_EPROTO);
}

/**
 * \brief Send verbatim data
 *
 * \a reply_len should be max bytes expected + 1
 *
 * If \a term is NULL then will read \a reply_len bytes exactly and reply will not be '\0' terminated.
 * \param rig The rig handle
 * \param send The buffer containing the data to be sent
 * \param send_len The length of send buffer
 * \param reply The buffer that will contain the data to be received
 * \param reply_len The length of the reply buffer
 * \param term The optional 1-char string that will terminate the read
 *
 * \return the number of bytes read if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 */
HAMLIB_EXPORT(int) rig_send_raw(RIG *rig, const unsigned char *send,
                                int send_len, unsigned char *reply, int reply_len,
                                unsigned char *term)
{
    int retval = RIG_OK;
    int write_result = RIG_OK;
    rig_raw_complete_t complete = rig->private_addr->raw_complete;
    rig_raw_prepare_t prepare = rig->private_addr->raw_prepare;

    if (reply != NULL && reply_len < 1) { return -RIG_EINVAL; }

    if (prepare || complete) { rig_lock(rig, 1); }

    if (prepare) { retval = prepare(rig, send, send_len); }

    if (retval == RIG_OK)
    {
        retval = rig_send_raw_unlocked(rig, send, send_len, reply, reply_len,
                                       term, &write_result);

        if (complete)
        {
            complete(rig, write_result);
        }
    }

    if (prepare || complete) { rig_lock(rig, 0); }

    return retval;
}

HAMLIB_EXPORT(int) rig_set_lock_mode(RIG *rig, int mode)
{
    int retcode;

    if (rig->caps->set_lock_mode)
    {
        retcode = rig->caps->set_lock_mode(rig, mode);
    }
    else
    {
        STATE(rig)->lock_mode = mode;
        retcode = RIG_OK;
    }

    return (retcode);
}

HAMLIB_EXPORT(int) rig_get_lock_mode(RIG *rig, int *mode)
{
    int retcode;

    if (rig->caps->get_lock_mode)
    {
        retcode = rig->caps->get_lock_mode(rig, mode);
    }
    else
    {
        *mode = STATE(rig)->lock_mode;
        retcode = RIG_OK;
    }

    return (retcode);
}

HAMLIB_EXPORT(int) rig_is_model(RIG *rig, rig_model_t model)
{
    int is_rig;

    //a bit too verbose so disable this unless needed
    //rig_debug(RIG_DEBUG_TRACE, "%s(%d):%s called\n", __FILE__, __LINE__, __func__);
    is_rig = (model == rig->caps->rig_model) ? 1 : 0;

    return (is_rig); // RETURN is too verbose here
}


int morse_data_handler_set_keyspd(RIG *rig, int keyspd)
{
    struct rig_state *rs = STATE(rig);
    morse_data_handler_priv_data *morse_data_handler_priv =
        (morse_data_handler_priv_data *) rs->morse_data_handler_priv_data;
    morse_data_handler_priv->keyspd = keyspd;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: keyspd=%d\n", __func__, keyspd);
    return RIG_OK;
}

/**
 * \brief Get the address of a Hamlib data structure
 * \param rig Pointer to main data anchor
 * \param idx enum for which pointer requested
 *
 * Get the address of a structure without relying on changeable
 *   internal data organization.
 *
 * \retval The address of the enumed structure, NULL if error
 *
 * Note: This is meant for use by the HAMLIB_???PORT macros mostly. Only
 *  compatibility with them is supported.
 *
 * \sa amp_data_pointer(), rot_data_pointer()
 */
HAMLIB_EXPORT(void *) rig_data_pointer(RIG *rig, rig_ptrx_t idx)
{

    if (!rig)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: missing rig\n", __func__);
        return NULL;
    }

    switch (idx)
    {
    case RIG_PTRX_RIGPORT:
        return RIGPORT(rig);

    case RIG_PTRX_PTTPORT:
        return PTTPORT(rig);

    case RIG_PTRX_DCDPORT:
        return DCDPORT(rig);

    case RIG_PTRX_CACHE:
        return rig->cache_addr;

    case RIG_PTRX_STATE:
        return STATE(rig);

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: Invalid data index=%d\n", __func__, idx);
        return NULL;
    }
}
