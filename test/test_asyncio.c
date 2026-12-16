/*
 * Hamlib asynchronous port lifecycle tests, run without a radio or network
 * peer.
 *
 * Async operation has three distinct states: async_data_enabled records the
 * requested configuration, the pipes carry the reader's responses, and
 * port.asyncio routes frontend reads through those pipes only while the
 * reader owns the physical port.  Starting the reader or the Morse handler
 * either leaves the thread running or leaves nothing behind.  Only the
 * reader's start and stop close the pipes, so closing any other port closes
 * that port alone.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "hamlib/port.h"
#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "hamlib/rotator.h"
#include "cache.h"
#include "event.h"
#include "iofunc.h"
#include "misc.h"
#include "network.h"
#include "rig_internal.h"

#ifdef _WIN32
#include "asyncpipe.h"
#endif

/* A private model number avoids loading or modifying a production backend. */
#define TEST_ASYNC_MODEL RIG_MAKE_MODEL(RIG_DUMMY, 999)
#define TEST_FRAME_BYTE 0x5a
#define TEST_ASYNC_FRAME_BYTE 0xa5
#define TEST_SPECTRUM_LINE_LENGTH 1024

static int backend_opened_in_direct_mode;
static int backend_closed_in_direct_mode;
static int frame_sent;
/* Set by a test once rig_open() has returned; read by the reader thread. */
static int reader_logs_error;
/* Set by a test: the reader receives one frame that is not a reply. */
static int reader_gets_async_frame;
/* Set by a test: the VFO whose frequency change that frame reports. */
static vfo_t reader_event_vfo = RIG_VFO_A;
/* Set by a test: a stop reaches the reader while it handles that frame. */
static int reader_stopped_in_frame;
static int reader_left_frame;
/* Set by a test: the reader publishes spectrum lines until it is stopped. */
static int reader_floods_spectrum;
static int spectrum_lines_fired;
/* Set by the reader when it starts to handle a frame that is not a reply. */
static int reader_in_frame;
/* Set by the reader when it waits for a frame; it logs nothing there. */
static int reader_waits_for_frame;

/* The backend's open and close hooks run while no reader owns the port. */
static int stub_rig_open(RIG *rig)
{
    hamlib_port_t *port = RIGPORT(rig);

    backend_opened_in_direct_mode = !port->asyncio
                                    && !port_async_is_prepared(port);
    return backend_opened_in_direct_mode ? RIG_OK : -RIG_EINTERNAL;
}

static int stub_rig_close(RIG *rig)
{
    hamlib_port_t *port = RIGPORT(rig);

    backend_closed_in_direct_mode = !port->asyncio
                                    && !port_async_is_prepared(port);
    return RIG_OK;
}

static int stub_read_frame_direct(RIG *rig, size_t buffer_length,
                                  const unsigned char *buffer)
{
    if (!frame_sent && buffer_length > 0)
    {
        /* The callback ABI const-qualifies what is actually its output buffer. */
        ((unsigned char *) buffer)[0] = TEST_FRAME_BYTE;
        frame_sent = 1;
        return 1;
    }

    __atomic_store_n(&reader_waits_for_frame, 1, __ATOMIC_RELEASE);

    /* Keep the reader alive until the normal stop path asks it to exit. */
    while (STATE(rig)->async_data_handler_thread_run)
    {
        if (__atomic_exchange_n(&reader_gets_async_frame, 0, __ATOMIC_ACQ_REL))
        {
            ((unsigned char *) buffer)[0] = TEST_ASYNC_FRAME_BYTE;
            return 1;
        }

        if (__atomic_load_n(&reader_logs_error, __ATOMIC_ACQUIRE))
        {
            /* Too long for rig_debug()'s stack buffer, so it allocates one. */
            rig_debug(RIG_DEBUG_ERR, "%s: %02000d\n", __func__, 0);
            return -RIG_EIO;
        }

        hl_usleep(1000);
    }

    return -RIG_ETIMEOUT;
}

static int stub_is_async_frame(RIG *rig, size_t frame_length,
                               const unsigned char *frame)
{
    (void) rig;
    (void) frame_length;
    /* Any other byte is a command response that belongs in the pipe. */
    return frame[0] == TEST_ASYNC_FRAME_BYTE;
}

static void note_reader_left_frame(void *arg)
{
    (void) arg;
    __atomic_store_n(&reader_left_frame, 1, __ATOMIC_RELEASE);
}

/* One spectrum line of the given level, as a rig with a scope reports it. */
static int fire_spectrum_line(RIG *rig, unsigned char level)
{
    unsigned char data[TEST_SPECTRUM_LINE_LENGTH];
    struct rig_spectrum_line line =
    {
        /* What Hamlib divides by when it draws the line into the log. */
        .data_level_max = 160,
        .spectrum_data_length = sizeof(data),
        .spectrum_data = data,
    };

    memset(data, level, sizeof(data));
    return rig_fire_spectrum_event(rig, &line);
}

/* Publishes spectrum lines for as long as the flag is set. */
static void publish_spectrum_lines(RIG *rig, const int *wanted)
{
    while (__atomic_load_n(wanted, __ATOMIC_ACQUIRE))
    {
        fire_spectrum_line(rig, 0x11);
        __atomic_add_fetch(&spectrum_lines_fired, 1, __ATOMIC_ACQ_REL);
    }
}

static int stub_process_async_frame(RIG *rig, size_t frame_length,
                                    const unsigned char *frame)
{
    int status;

    (void) frame_length;
    (void) frame;
    __atomic_store_n(&reader_in_frame, 1, __ATOMIC_RELEASE);

    if (__atomic_exchange_n(&reader_stopped_in_frame, 0, __ATOMIC_ACQ_REL))
    {
        /* Takes effect where the reader next can be cancelled. */
        pthread_cancel(pthread_self());
    }

    pthread_cleanup_push(note_reader_left_frame, NULL);
    /* A frequency and a mode change from the rig: into the cache, to the
     * multicast publisher and to the application's callback. */
    status = rig_fire_freq_event(rig, reader_event_vfo, 14074000);

    if (status == RIG_OK)
    {
        status = rig_fire_mode_event(rig, RIG_VFO_A, RIG_MODE_USB, 2400);
    }

    publish_spectrum_lines(rig, &reader_floods_spectrum);
    pthread_cleanup_pop(1);
    return status;
}

/* A private backend keeps rig_open()/rig_close() real while replacing only I/O. */
static struct rig_caps async_caps =
{
    .rig_model = TEST_ASYNC_MODEL,
    .model_name = "Async lifecycle test",
    .mfg_name = "Hamlib",
    .version = "1",
    .copyright = "LGPL",
    .status = RIG_STATUS_STABLE,
    .rig_type = RIG_TYPE_TRANSCEIVER,
    .port_type = RIG_PORT_NONE,
    .timeout = 200,
    .retry = 0,
    .rig_open = stub_rig_open,
    .rig_close = stub_rig_close,
    .async_data_supported = 1,
    .read_frame_direct = stub_read_frame_direct,
    .is_async_frame = stub_is_async_frame,
    .process_async_frame = stub_process_async_frame,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS,
};

static RIG *new_test_rig(int async_enabled)
{
    static int registered;
    RIG *rig;

    if (!registered)
    {
        if (rig_register(&async_caps) != RIG_OK)
        {
            return NULL;
        }

        registered = 1;
    }

    rig = rig_init(TEST_ASYNC_MODEL);

    if (rig != NULL)
    {
        STATE(rig)->async_data_enabled = async_enabled;
        /* Polling would add an unrelated background thread to this fixture. */
        STATE(rig)->poll_interval = 0;
    }

    return rig;
}

/* A copy of async_caps under its own model number, changed by the caller. */
static RIG *new_variant_rig(struct rig_caps *variant, rig_model_t model,
                            rig_port_t port_type,
                            int (*read_frame_direct)(RIG *, size_t,
                                    const unsigned char *))
{
    RIG *rig;

    if (variant->rig_model == RIG_MODEL_NONE)
    {
        *variant = async_caps;
        variant->rig_model = model;
        variant->port_type = port_type;
        variant->read_frame_direct = read_frame_direct;

        if (rig_register(variant) != RIG_OK)
        {
            variant->rig_model = RIG_MODEL_NONE;
            return NULL;
        }
    }

    rig = rig_init(model);

    if (rig != NULL)
    {
        STATE(rig)->async_data_enabled = 1;
        STATE(rig)->poll_interval = 0;
    }

    return rig;
}

/* Deterministically exercise pthread_create() rollback without interposition. */
static int fail_thread_start(pthread_t *thread, void *(*routine)(void *),
                             void *arg)
{
    (void) thread;
    (void) routine;
    (void) arg;
    return EAGAIN;
}

/* Prepared pipes must work before, and remain distinct from, active routing. */
static void test_sync_pipe_is_separate_from_active_routing(void)
{
    hamlib_port_t port;
    unsigned char sent = TEST_FRAME_BYTE;
    unsigned char received = 0;
    unsigned char error = (unsigned char) -RIG_EIO;

    memset(&port, 0, sizeof(port));
    port.fd = -1;
    port.type.rig = RIG_PORT_NONE;
    port.timeout = 200;
    port.asyncio = 1;

    /* Opening a port always establishes direct mode; startup prepares later. */
    TEST_ASSERT(port_open(&port) == RIG_OK);
    TEST_CHECK(!port.asyncio);
    TEST_CHECK(!port_async_is_prepared(&port));
    TEST_ASSERT(port_prepare_async(&port) == RIG_OK);
    TEST_CHECK(!port.asyncio);
    TEST_CHECK(port_async_is_prepared(&port));

    /* Replies go into the pipe whatever the flag, never back to the rig. */
    TEST_CHECK(write_block_sync(&port, &sent, 1) == 1);
    port.asyncio = 1;
    TEST_CHECK(read_block(&port, &received, 1) == 1);
    TEST_CHECK(received == sent);

    /* Error codes take the same way. */
    port.asyncio = 0;
    TEST_CHECK(write_block_sync_error(&port, &error, 1) == 1);

    port_cleanup_async(&port);
    TEST_CHECK(!port.asyncio);
    TEST_CHECK(!port_async_is_prepared(&port));
    TEST_CHECK(port_close(&port, port.type.rig) == RIG_OK);
}

/* The complete open/close path transfers port ownership to and from the reader. */
static void test_reader_owns_port_only_while_running(void)
{
    RIG *rig;
    unsigned char received = 0;

    backend_opened_in_direct_mode = 0;
    frame_sent = 0;
    rig = new_test_rig(1);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(backend_opened_in_direct_mode);
    TEST_CHECK(RIGPORT(rig)->asyncio);
    TEST_CHECK(port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data != NULL);
    TEST_CHECK(read_block(RIGPORT(rig), &received, 1) == 1);
    TEST_CHECK(received == TEST_FRAME_BYTE);

    backend_closed_in_direct_mode = 0;
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(backend_closed_in_direct_mode);
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(!STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

enum { READER_IDLE, INJECT_ERROR, ERROR_SENT };
static int error_state;

static int read_transaction_error(RIG *rig, size_t length,
                                  const unsigned char *buffer)
{
    (void) rig;
    (void) length;
    (void) buffer;

    switch (__atomic_load_n(&error_state, __ATOMIC_ACQUIRE))
    {
    case INJECT_ERROR:
        __atomic_store_n(&error_state, ERROR_SENT, __ATOMIC_RELEASE);
        return -RIG_EIO;

    case ERROR_SENT:
        /* The next read proves the handler finished routing the error. */
        __atomic_store_n(&error_state, READER_IDLE, __ATOMIC_RELEASE);
        break;
    }

    return -RIG_ETIMEOUT;
}

static void check_reader_error(hamlib_port_t *port, int expected)
{
    unsigned char error = 0;
    int i;

    __atomic_store_n(&error_state, INJECT_ERROR, __ATOMIC_RELEASE);

    for (i = 0; i < 1000; i++)
    {
        if (__atomic_load_n(&error_state, __ATOMIC_ACQUIRE) == READER_IDLE)
        {
            break;
        }

        hl_usleep(10000);
    }

    TEST_ASSERT(i < 1000);
#ifdef _WIN32
    DWORD available;
    TEST_ASSERT(PeekNamedPipe(port->sync_data_error_pipe->read, &error, 1,
                              NULL, &available, NULL));
    TEST_CHECK(available == (DWORD) expected);
#else
    /* The error pipe is nonblocking. */
    ssize_t n = read(port->fd_sync_error_read, &error, 1);
    TEST_CHECK(expected ? n == 1 : (n == -1 && errno == EAGAIN));
#endif

    if (expected)
    {
        TEST_CHECK(error == (unsigned char) -RIG_EIO);
    }
}

static void test_reader_error_requires_active_transaction(void)
{
    static struct rig_caps caps;
    RIG *rig = new_variant_rig(&caps, RIG_MAKE_MODEL(RIG_DUMMY, 996),
                               RIG_PORT_NONE, read_transaction_error);

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    /* An error after a request ends must not leak into the next one. */
    set_transaction_active(rig);
    set_transaction_inactive(rig);
    check_reader_error(RIGPORT(rig), 0);

    set_transaction_active(rig);
    check_reader_error(RIGPORT(rig), 1);
    set_transaction_inactive(rig);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* A backend that opens its own transport may still read its frames through
 * the reader thread. */
static void test_backend_managed_port_keeps_its_reader(void)
{
    static struct rig_caps caps;
    RIG *rig;
    unsigned char received = 0;

    frame_sent = 0;
    rig = new_variant_rig(&caps, RIG_MAKE_MODEL(RIG_DUMMY, 998), RIG_PORT_CUSTOM,
                          stub_read_frame_direct);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(rig_open(rig) == RIG_OK);

    /* Without the reader, read_block() would read the port itself. */
    if (TEST_CHECK_(STATE(rig)->async_data_handler_priv_data != NULL,
                    "the reader runs on a backend-managed port"))
    {
        TEST_CHECK(read_block(RIGPORT(rig), &received, 1) == 1);
        TEST_CHECK(received == TEST_FRAME_BYTE);
    }

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* A backend with no read_frame_direct() takes the rig's frames itself: no
 * reader starts, and the async setting stays as it was set. */
static void test_backend_without_frame_reader_starts_no_reader(void)
{
    static struct rig_caps caps;
    RIG *rig;

    rig = new_variant_rig(&caps, RIG_MAKE_MODEL(RIG_DUMMY, 997), RIG_PORT_NONE,
                          NULL);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(STATE(rig)->async_data_enabled);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* Bionic cannot cancel a thread, and Hamlib does not try to there. */
#ifndef __ANDROID__
/* Waits up to five seconds for a flag that another thread sets. */
static int wait_for(const int *flag)
{
    int i;

    for (i = 0; i < 5000 && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(1000);
    }

    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static pthread_t test_thread;
static int hold_reader_log;
static int reader_in_log;
static int log_returned;
static int close_returned;
static int close_status;

static void *close_rig(void *arg)
{
    close_status = rig_close((RIG *) arg);
    __atomic_store_n(&close_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* The debug lock is one for the process.  With it lost, or held by a reader
 * that nothing stops, the next test that logs would hang if it ran in this
 * process, as it does with --no-exec. */
static void fail_and_end_process(const char *what)
{
    TEST_CHECK_(0, "%s", what);
    exit(EXIT_FAILURE);
}

/* rig_close() on its own thread, so that a hang fails the test instead of
 * stopping it. */
static int rig_close_returns(RIG *rig, pthread_t *closer)
{
    __atomic_store_n(&close_returned, 0, __ATOMIC_RELEASE);

    if (pthread_create(closer, NULL, close_rig, rig) != 0)
    {
        /* The reader a test holds in a callback stays there. */
        fail_and_end_process("no thread for rig_close()");
    }

    return wait_for(&close_returned);
}

/* Holds the reader inside rig_debug(), with the debug lock taken. */
static int hold_reader_in_log(enum rig_debug_level_e level, rig_ptr_t arg,
                              const char *fmt, va_list ap)
{
    (void) level;
    (void) arg;
    (void) fmt;
    (void) ap;

    if (!pthread_equal(pthread_self(), test_thread))
    {
        __atomic_store_n(&reader_in_log, 1, __ATOMIC_RELEASE);

        while (__atomic_load_n(&hold_reader_log, __ATOMIC_ACQUIRE))
        {
            hl_usleep(1000);
            pthread_testcancel();
        }
    }

    return 0;
}

static void *log_one_error(void *arg)
{
    (void) arg;
    rig_debug(RIG_DEBUG_ERR, "%s: logged after the reader stopped\n", __func__);
    __atomic_store_n(&log_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Stopping the reader cancels its thread.  A reader cancelled while it logs
 * must not keep the debug lock, or every later rig_debug() call would hang. */
static void test_reader_stopped_while_logging_releases_debug_lock(void)
{
    RIG *rig = new_test_rig(1);
    pthread_t closer;
    pthread_t logger;

    TEST_ASSERT(rig != NULL);
    test_thread = pthread_self();
    /* Only error messages reach the callback. */
    rig_set_debug(RIG_DEBUG_ERR);
    rig_set_debug_callback(hold_reader_in_log, NULL);
    __atomic_store_n(&hold_reader_log, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_in_log, 0, __ATOMIC_RELEASE);
    /* The reader has no frame to deliver, it only waits. */
    frame_sent = 1;

    TEST_ASSERT(rig_open(rig) == RIG_OK);

    /* Only now: rig_open() logs too, and would wait for the held lock. */
    __atomic_store_n(&reader_logs_error, 1, __ATOMIC_RELEASE);

    if (!wait_for(&reader_in_log))
    {
        fail_and_end_process("the reader logged no error");
    }

    /* The callback holds the reader, and the lock, until this has returned. */
    if (!rig_close_returns(rig, &closer))
    {
        fail_and_end_process(
            "rig_close() does not stop a reader that is logging");
    }

    TEST_CHECK(pthread_join(closer, NULL) == 0);
    __atomic_store_n(&hold_reader_log, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_logs_error, 0, __ATOMIC_RELEASE);

    if (pthread_create(&logger, NULL, log_one_error, NULL) != 0)
    {
        fail_and_end_process("no thread to log from");
    }

    if (!wait_for(&log_returned))
    {
        fail_and_end_process(
            "rig_debug() hangs once the reader was stopped while logging");
    }

    TEST_CHECK(pthread_join(logger, NULL) == 0);

    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

static int cache_used;

/* Keeps the reader in the first warning the cache logs for a VFO it does not
 * know, as a log callback that waits for its output would. */
static int hold_reader_in_cache_log(enum rig_debug_level_e level,
                                    rig_ptr_t arg, const char *fmt, va_list ap)
{
    (void) level;
    (void) arg;
    (void) ap;

    if (!pthread_equal(pthread_self(), test_thread)
            && strstr(fmt, "unknown vfo") != NULL
            && !__atomic_exchange_n(&reader_in_log, 1, __ATOMIC_ACQ_REL))
    {
        while (__atomic_load_n(&hold_reader_log, __ATOMIC_ACQUIRE))
        {
            hl_usleep(1000);
            pthread_testcancel();
        }
    }

    return 0;
}

static void *use_cache_and_log(void *arg)
{
    /* The cache warns again. */
    rig_set_cache_freq((RIG *) arg, RIG_VFO_TX, 7074000);
    __atomic_store_n(&cache_used, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* The reader updates the cache with each frame, and the cache warns about an
 * update it cannot make.  A log callback may keep the reader waiting there.
 * rig_close() stops the reader all the same, and the cache and the log stay
 * usable. */
static void test_reader_stopped_in_a_cache_log_keeps_no_lock(void)
{
    RIG *rig = new_test_rig(1);
    pthread_t closer;
    pthread_t other;

    TEST_ASSERT(rig != NULL);
    test_thread = pthread_self();
    frame_sent = 1;
    __atomic_store_n(&hold_reader_log, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_in_log, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&cache_used, 0, __ATOMIC_RELEASE);
    /* The cache keeps no frequency for this VFO. */
    reader_event_vfo = RIG_VFO_TX;
    /* Set before the reader starts, which reads both when it logs. */
    rig_set_debug(RIG_DEBUG_WARN);
    rig_set_debug_callback(hold_reader_in_cache_log, NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);

    if (!wait_for(&reader_in_log))
    {
        fail_and_end_process("the reader logged no cache warning");
    }

    /* The callback holds the reader until rig_close() has returned. */
    if (!rig_close_returns(rig, &closer))
    {
        fail_and_end_process(
            "rig_close() does not return with the reader in a cache log");
    }

    TEST_CHECK(pthread_join(closer, NULL) == 0);
    __atomic_store_n(&hold_reader_log, 0, __ATOMIC_RELEASE);
    reader_event_vfo = RIG_VFO_A;

    if (pthread_create(&other, NULL, use_cache_and_log, rig) != 0)
    {
        fail_and_end_process("no thread to use the cache from");
    }

    if (!wait_for(&cache_used))
    {
        fail_and_end_process(
            "the cache hangs once the reader was stopped in a cache log");
    }

    TEST_CHECK(pthread_join(other, NULL) == 0);

    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

static int hold_reader_callback;
static int reader_in_callback;

/* An application's callback that waits where a thread can be cancelled. */
static int hold_reader_in_mode_event(RIG *rig, vfo_t vfo, rmode_t mode,
                                     pbwidth_t width, rig_ptr_t arg)
{
    (void) rig;
    (void) vfo;
    (void) mode;
    (void) width;
    (void) arg;

    __atomic_store_n(&reader_in_callback, 1, __ATOMIC_RELEASE);

    while (__atomic_load_n(&hold_reader_callback, __ATOMIC_ACQUIRE))
    {
        hl_usleep(1000);
        pthread_testcancel();
    }

    return RIG_OK;
}

/* The reader calls the application's event callbacks.  rig_close() stops a
 * reader that waits in one; the callback may wait for something the
 * application does only after rig_close(). */
static void test_rig_close_stops_a_reader_waiting_in_an_event_callback(void)
{
    RIG *rig = new_test_rig(1);
    pthread_t closer;
    int closed;

    TEST_ASSERT(rig != NULL);
    frame_sent = 1;
    __atomic_store_n(&hold_reader_callback, 1, __ATOMIC_RELEASE);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    /* Callbacks can be set on an open rig only; the reader has no frame yet. */
    TEST_ASSERT(rig_set_mode_callback(rig, hold_reader_in_mode_event, NULL)
                == RIG_OK);

    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(wait_for(&reader_in_callback),
                 "the reader did not call the mode callback");

    closed = rig_close_returns(rig, &closer);
    __atomic_store_n(&hold_reader_callback, 0, __ATOMIC_RELEASE);
    TEST_CHECK_(closed, "rig_close() waits for the application's callback");
    TEST_CHECK(pthread_join(closer, NULL) == 0);

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* Set by a test, cleared by the callback that makes the call. */
static int (*callback_calls)(RIG *rig);
static int callback_call_status;
static int callback_returned;

/* An application's callback that calls a function on its own rig once. */
static int call_from_mode_event(RIG *rig, vfo_t vfo, rmode_t mode,
                                pbwidth_t width, rig_ptr_t arg)
{
    int (*call)(RIG *rig) = callback_calls;

    (void) vfo;
    (void) mode;
    (void) width;
    (void) arg;

    if (call != NULL)
    {
        callback_calls = NULL;
        __atomic_store_n(&callback_call_status, call(rig), __ATOMIC_RELEASE);
    }

    __atomic_store_n(&callback_returned, 1, __ATOMIC_RELEASE);
    return RIG_OK;
}

/* A callback that the reader runs cannot open, close or release its own rig:
 * the call returns -RIG_EINVAL, the reader handles the next frame, and the
 * application closes the rig as usual. */
static void check_callback_cannot_call(int (*call)(RIG *rig))
{
    RIG *rig = new_test_rig(1);

    TEST_ASSERT(rig != NULL);
    frame_sent = 1;
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(rig_set_mode_callback(rig, call_from_mode_event, NULL)
                == RIG_OK);

    callback_calls = call;
    __atomic_store_n(&callback_returned, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);
    TEST_CHECK_(wait_for(&callback_returned),
                "the call did not return to the callback");
    TEST_CHECK(__atomic_load_n(&callback_call_status, __ATOMIC_ACQUIRE)
               == -RIG_EINVAL);

    __atomic_store_n(&callback_returned, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);
    TEST_CHECK_(wait_for(&callback_returned),
                "the reader handles no next frame");

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

static void test_callback_cannot_open_its_own_rig(void)
{
    check_callback_cannot_call(rig_open);
}

static void test_callback_cannot_close_its_own_rig(void)
{
    check_callback_cannot_call(rig_close);
}

static void test_callback_cannot_clean_up_its_own_rig(void)
{
    check_callback_cannot_call(rig_cleanup);
}
#endif

/* Configuration off means neither pipes nor a reader should be created. */
static void test_disabled_async_never_prepares_routing(void)
{
    RIG *rig;

    backend_opened_in_direct_mode = 0;
    rig = new_test_rig(0);
    TEST_ASSERT(rig != NULL);

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(backend_opened_in_direct_mode);
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(!STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* skip_init deliberately bypasses background startup even when configured. */
static void test_skip_init_never_prepares_routing(void)
{
    RIG *rig;
    int status;

    backend_opened_in_direct_mode = 0;
    rig = new_test_rig(1);
    TEST_ASSERT(rig != NULL);

    skip_init = 1;
    status = rig_open(rig);
    skip_init = 0;

    TEST_ASSERT(status == RIG_OK);
    TEST_CHECK(backend_opened_in_direct_mode);
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(!STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* skip_init is one variable for all rigs: an application may set it for
 * another handle and then close a rig whose reader runs.  The reader reads
 * the port that rig_close() closes, so it stops whatever skip_init says. */
static void test_rig_close_with_skip_init_stops_the_reader(void)
{
    RIG *rig = new_test_rig(1);
    int status;
#ifndef _WIN32
    int pipe_fd[4];
    int i;
#endif

    frame_sent = 0;
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(STATE(rig)->async_data_handler_thread_run);
#ifndef _WIN32
    pipe_fd[0] = RIGPORT(rig)->fd_sync_read;
    pipe_fd[1] = RIGPORT(rig)->fd_sync_write;
    pipe_fd[2] = RIGPORT(rig)->fd_sync_error_read;
    pipe_fd[3] = RIGPORT(rig)->fd_sync_error_write;
#endif

    skip_init = 1;
    status = rig_close(rig);
    skip_init = 0;

    TEST_CHECK(status == RIG_OK);
    /* Fatal: rig_cleanup() would free the memory a remaining reader uses. */
    TEST_ASSERT_(!STATE(rig)->async_data_handler_thread_run
                 && STATE(rig)->async_data_handler_priv_data == NULL,
                 "the reader still runs on the closed port");
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
#ifndef _WIN32

    for (i = 0; i < 4; i++)
    {
        TEST_CHECK_(fcntl(pipe_fd[i], F_GETFD) == -1 && errno == EBADF,
                    "pipe descriptor %d was left open", pipe_fd[i]);
    }

#endif

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* Reader creation failure must undo pipe preparation and all published state. */
static void test_failed_reader_start_rolls_back_state(void)
{
    RIG *rig = new_test_rig(1);

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(port_open(RIGPORT(rig)) == RIG_OK);
    TEST_CHECK(rig_async_data_handler_start(rig, fail_thread_start)
               == -RIG_EINTERNAL);
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(!STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->async_data_handler_priv_data == NULL);

    TEST_CHECK(port_close(RIGPORT(rig), RIGPORT(rig)->type.rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* Morse creation has no pipes, but owns the same run-flag/private-data invariant. */
static void test_failed_morse_thread_start_rolls_back_state(void)
{
    RIG *rig = new_test_rig(0);

    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_morse_data_handler_start(rig, fail_thread_start)
               == -RIG_EINTERNAL);
    TEST_CHECK(!STATE(rig)->morse_data_handler_thread_run);
    TEST_CHECK(STATE(rig)->morse_data_handler_priv_data == NULL);
    TEST_CHECK(STATE(rig)->fifo_morse == NULL);

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* A second rig_open() on an open rig fails and closes the port, so that the
 * next rig_open() starts over.  The reader reading that port stops with it and
 * leaves no pipes behind. */
static void test_second_rig_open_stops_the_reader(void)
{
    RIG *rig = new_test_rig(1);
#ifndef _WIN32
    int pipe_fd[4];
    int i;
#endif

    frame_sent = 0;
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(port_async_is_prepared(RIGPORT(rig)));
#ifndef _WIN32
    pipe_fd[0] = RIGPORT(rig)->fd_sync_read;
    pipe_fd[1] = RIGPORT(rig)->fd_sync_write;
    pipe_fd[2] = RIGPORT(rig)->fd_sync_error_read;
    pipe_fd[3] = RIGPORT(rig)->fd_sync_error_write;
#endif

    TEST_CHECK(rig_open(rig) == -RIG_EINVAL);
    TEST_ASSERT_(!STATE(rig)->async_data_handler_thread_run
                 && STATE(rig)->async_data_handler_priv_data == NULL,
                 "the reader still runs on the closed port");
    TEST_CHECK(!RIGPORT(rig)->asyncio);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
#ifndef _WIN32

    for (i = 0; i < 4; i++)
    {
        TEST_CHECK_(fcntl(pipe_fd[i], F_GETFD) == -1 && errno == EBADF,
                    "pipe descriptor %d was left open", pipe_fd[i]);
    }

#endif

    TEST_CHECK(rig_open(rig) == RIG_OK);
    TEST_CHECK(STATE(rig)->async_data_handler_thread_run);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(!port_async_is_prepared(RIGPORT(rig)));
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

#ifndef _WIN32
/* A socket of the given type on a free loopback port; returns the port. */
static int bind_to_loopback(int type, int *fd)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    *fd = socket(AF_INET, type, 0);
    TEST_ASSERT(*fd >= 0);
    TEST_ASSERT(bind(*fd, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    TEST_ASSERT(getsockname(*fd, (struct sockaddr *) &addr, &len) == 0);
    return ntohs(addr.sin_port);
}

#ifndef __ANDROID__
static int mode_event_fired;

static void *fire_mode_event(void *arg)
{
    rig_fire_mode_event((RIG *) arg, RIG_VFO_A, RIG_MODE_CW, 500);
    __atomic_store_n(&mode_event_fired, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* A reader stopped with its record must not stay counted as a writer of the
 * multicast publisher: rig_close() would wait for it for ever. */
static void check_rig_close_waits_for_no_writer(RIG *rig)
{
    pthread_t closer;

    if (!rig_close_returns(rig, &closer))
    {
        fail_and_end_process("rig_close() waits for a writer that is gone");
    }

    TEST_CHECK(pthread_join(closer, NULL) == 0);
    TEST_CHECK(close_status == RIG_OK);
}

/* The reader hands each event to the multicast publisher under the
 * publisher's write lock, and can be cancelled in the hand-over.  A stop that
 * reaches the reader there must not end it with the lock taken, or the next
 * event from any thread would wait for the lock for ever. */
static void test_reader_stopped_while_publishing_keeps_no_lock(void)
{
    RIG *rig = new_test_rig(1);
    struct timeval timeout = { 5, 0 };
    pthread_t other;
    char packet[16];
    char port[16];
    int listener;

    TEST_ASSERT(rig != NULL);
    frame_sent = 1;
    __atomic_store_n(&mode_event_fired, 0, __ATOMIC_RELEASE);
    /* The publisher sends to this socket instead of a multicast group. */
    snprintf(port, sizeof(port), "%d", bind_to_loopback(SOCK_DGRAM, &listener));
    TEST_ASSERT(setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                           sizeof(timeout)) == 0);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "multicast_data_addr"),
                             "127.0.0.1") == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "multicast_data_port"),
                             port) == RIG_OK);
    /* Logging nothing leaves the hand-over as the first place where the
     * reader can be cancelled. */
    rig_set_debug(RIG_DEBUG_NONE);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(STATE(rig)->multicast_publisher_priv_data != NULL);

    /* Other tests have set it, and may have run in this process. */
    __atomic_store_n(&reader_left_frame, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_stopped_in_frame, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);
    TEST_ASSERT_(wait_for(&reader_left_frame), "the reader handled no frame");

    TEST_ASSERT(pthread_create(&other, NULL, fire_mode_event, rig) == 0);
    TEST_ASSERT_(wait_for(&mode_event_fired),
                 "the publisher's write lock was left taken");
    TEST_CHECK(pthread_join(other, NULL) == 0);
    TEST_CHECK_(recv(listener, packet, sizeof(packet), 0) > 0,
                "the next event was not published");

    check_rig_close_waits_for_no_writer(rig);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static int publisher_queue_failed;
static int publisher_seen_without_queue;

/* Looks for the publisher where a thread with an event would, at the moment
 * the start reports that it has no queue. */
static int look_for_publisher_without_queue(enum rig_debug_level_e level,
        rig_ptr_t arg, const char *fmt, va_list ap)
{
    RIG *rig = arg;

    (void) level;
    (void) ap;

    /* The message of the queue itself: the start has not cleaned up yet. */
    if (strstr(fmt, "data pipe creation failed with status=") != NULL)
    {
        publisher_queue_failed = 1;

        if (STATE(rig)->multicast_publisher_priv_data != NULL)
        {
            publisher_seen_without_queue = 1;
        }
    }

    return RIG_OK;
}

/* rig_open() starts the reader before the multicast publisher, so the reader
 * can have an event while the publisher is set up.  An event goes to the
 * publisher it finds in the rig state, so none may be there before its queue
 * is.  Here the queue cannot be made at all. */
static void test_publisher_without_a_queue_is_not_in_rig_state(void)
{
    RIG *rig = new_test_rig(1);
    struct rlimit limit;
    struct rlimit one_left;
    int lowest_free;
    int restored;
    int status;

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    lowest_free = open("/dev/null", O_RDONLY);
    TEST_ASSERT(lowest_free >= 0);
    close(lowest_free);
    publisher_queue_failed = 0;
    publisher_seen_without_queue = 0;
    rig_set_debug(RIG_DEBUG_ERR);
    rig_set_debug_callback(look_for_publisher_without_queue, rig);
    /* One descriptor is left: the publisher's UDP socket takes it, and its
     * queue gets none. */
    one_left = limit;
    one_left.rlim_cur = lowest_free + 1;
    TEST_ASSERT(setrlimit(RLIMIT_NOFILE, &one_left) == 0);
    status = network_multicast_publisher_start(rig, "127.0.0.1", 4532,
             RIG_MULTICAST_TRANSCEIVE);
    restored = setrlimit(RLIMIT_NOFILE, &limit);
    rig_set_debug_callback(NULL, NULL);
    test_debug_init();

    if (restored != 0)
    {
        fail_and_end_process("the descriptor limit was not restored");
    }

    TEST_CHECK(status == -RIG_EINTERNAL);
    TEST_CHECK_(publisher_queue_failed, "the queue was made all the same");
    TEST_CHECK_(!publisher_seen_without_queue,
                "a publisher without its queue was in the rig state");
    TEST_CHECK(STATE(rig)->multicast_publisher_priv_data == NULL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

static int hold_publisher;
static int publisher_held;
static int marker_line_published;
static int damaged_record_seen;
static int second_open_status;
static int second_open_returned;
static int marker_line_fired;
static int thread_floods_spectrum;
static int flood_returned;
/* A spectrum line of the reader and one of the test, as a snapshot has them. */
static char reader_line[2 * TEST_SPECTRUM_LINE_LENGTH + 1];
static char marker_line[2 * TEST_SPECTRUM_LINE_LENGTH + 1];

/* Follows the publisher thread in what it logs.  Holds it in a snapshot it is
 * about to send, as a log callback that waits for its output would, and then
 * tells a whole spectrum line from a damaged one. */
static int watch_publisher(enum rig_debug_level_e level, rig_ptr_t arg,
                           const char *fmt, va_list ap)
{
    const char *snapshot;

    (void) level;
    (void) arg;

    if (strstr(fmt, "multicast publisher data") != NULL)
    {
        /* Every message with these words reports a record that went wrong. */
        __atomic_store_n(&damaged_record_seen, 1, __ATOMIC_RELEASE);
        return 0;
    }

    if (strstr(fmt, "sending rig snapshot data") == NULL)
    {
        return 0;
    }

    if (__atomic_load_n(&hold_publisher, __ATOMIC_ACQUIRE)
            && !__atomic_exchange_n(&publisher_held, 1, __ATOMIC_ACQ_REL))
    {
        while (__atomic_load_n(&hold_publisher, __ATOMIC_ACQUIRE))
        {
            hl_usleep(1000);
        }

        return 0;
    }

    /* The function name, then the snapshot. */
    (void) va_arg(ap, const char *);
    snapshot = va_arg(ap, const char *);

    if (strstr(snapshot, "\"spectra\"") == NULL)
    {
        return 0;
    }

    if (strstr(snapshot, marker_line) != NULL)
    {
        __atomic_store_n(&marker_line_published, 1, __ATOMIC_RELEASE);
    }
    else if (strstr(snapshot, reader_line) == NULL)
    {
        __atomic_store_n(&damaged_record_seen, 1, __ATOMIC_RELEASE);
    }

    return 0;
}

static void *open_rig_again(void *arg)
{
    second_open_status = rig_open((RIG *) arg);
    __atomic_store_n(&second_open_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *fire_marker_line(void *arg)
{
    fire_spectrum_line((RIG *) arg, 0x22);
    __atomic_store_n(&marker_line_fired, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *flood_spectrum(void *arg)
{
    publish_spectrum_lines((RIG *) arg, &thread_floods_spectrum);
    __atomic_store_n(&flood_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Waits until no spectrum line has been published for a while: the queue to
 * the publisher is full.  Returns 0 if lines still go out after 5 s. */
static int spectrum_lines_stop(void)
{
    int fired = -1;
    int still = 0;
    int i;

    for (i = 0; i < 100 && still < 4; i++)
    {
        int now = __atomic_load_n(&spectrum_lines_fired, __ATOMIC_ACQUIRE);

        still = now > 0 && now == fired ? still + 1 : 0;
        fired = now;
        hl_usleep(50 * 1000);
    }

    return still == 4;
}

/* A publisher that does not take its records makes the reader wait with the
 * next one, on its own or behind another thread that waits there already.  A
 * second rig_open() stops the reader there too, and what the publisher gets
 * afterwards is whole records. */
static void check_reader_waiting_to_publish_is_stopped(int behind_a_thread)
{
    RIG *rig = new_test_rig(1);
    pthread_t opener;
    pthread_t flooder;
    pthread_t other;
    char port[16];
    int listener;
    int reader_waits;
    int opened;

    TEST_ASSERT(rig != NULL);
    frame_sent = 1;
    memset(reader_line, '1', sizeof(reader_line) - 1);
    memset(marker_line, '2', sizeof(marker_line) - 1);
    __atomic_store_n(&publisher_held, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&marker_line_published, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&damaged_record_seen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&second_open_returned, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&marker_line_fired, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&flood_returned, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&spectrum_lines_fired, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_in_frame, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_left_frame, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_waits_for_frame, 0, __ATOMIC_RELEASE);
    snprintf(port, sizeof(port), "%d", bind_to_loopback(SOCK_DGRAM, &listener));
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "multicast_data_addr"),
                             "127.0.0.1") == RIG_OK);
    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "multicast_data_port"),
                             port) == RIG_OK);
    /* The publisher logs the snapshots it sends only at this level. */
    rig_set_debug(RIG_DEBUG_CACHE);
    rig_set_debug_callback(watch_publisher, NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(STATE(rig)->multicast_publisher_priv_data != NULL);
    /* A reader that still logged its start would wait for the debug lock,
     * which the publisher is about to hold. */
    if (!wait_for(&reader_waits_for_frame))
    {
        /* The reader and the publisher keep running. */
        fail_and_end_process("the reader did not start to read");
    }

    /* This call logs nothing.  The publisher holds the debug lock from its
     * first snapshot on, so nothing else may log until it is let go. */
    __atomic_store_n(&hold_publisher, 1, __ATOMIC_RELEASE);
    TEST_CHECK(network_publish_rig_transceive_data(rig) == RIG_OK);

    if (!wait_for(&publisher_held))
    {
        fail_and_end_process("the publisher sent no snapshot");
    }

    rig_set_debug(RIG_DEBUG_NONE);

    if (behind_a_thread)
    {
        /* Another thread fills the queue to the publisher and waits there. */
        __atomic_store_n(&thread_floods_spectrum, 1, __ATOMIC_RELEASE);

        if (pthread_create(&flooder, NULL, flood_spectrum, rig) != 0)
        {
            fail_and_end_process("no thread to fill the queue from");
        }

        TEST_CHECK_(spectrum_lines_stop(),
                    "the other thread did not have to wait");
    }

    /* The reader publishes until the queue to the publisher is full. */
    __atomic_store_n(&reader_floods_spectrum, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);
    reader_waits = wait_for(&reader_in_frame) && spectrum_lines_stop();

    if (pthread_create(&opener, NULL, open_rig_again, rig) != 0)
    {
        fail_and_end_process("no thread for the second rig_open()");
    }

    opened = wait_for(&second_open_returned);

    /* From here on the publisher sends, and logs, what is in its queue. */
    __atomic_store_n(&reader_floods_spectrum, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_floods_spectrum, 0, __ATOMIC_RELEASE);
    rig_set_debug(RIG_DEBUG_CACHE);
    __atomic_store_n(&hold_publisher, 0, __ATOMIC_RELEASE);

    TEST_CHECK_(reader_waits, "the reader did not have to wait");
    TEST_CHECK_(opened, "the second rig_open() waits for the publisher");
    TEST_ASSERT(pthread_join(opener, NULL) == 0);
    TEST_CHECK(second_open_status == -RIG_EINVAL);
    TEST_CHECK_(__atomic_load_n(&reader_left_frame, __ATOMIC_ACQUIRE),
                "the reader was not stopped");

    if (behind_a_thread)
    {
        TEST_ASSERT_(wait_for(&flood_returned),
                     "the other thread still waits to publish");
        TEST_CHECK(pthread_join(flooder, NULL) == 0);
    }

    TEST_ASSERT(pthread_create(&other, NULL, fire_marker_line, rig) == 0);
    TEST_ASSERT_(wait_for(&marker_line_fired),
                 "the next spectrum line was not handed to the publisher");
    TEST_CHECK(pthread_join(other, NULL) == 0);
    TEST_CHECK_(wait_for(&marker_line_published),
                "the next spectrum line did not reach the publisher");
    TEST_CHECK_(!__atomic_load_n(&damaged_record_seen, __ATOMIC_ACQUIRE),
                "the publisher got a damaged record");

    rig_set_debug_callback(NULL, NULL);
    /* The third rig_open() reports the publisher that still runs. */
    rig_set_debug(RIG_DEBUG_NONE);
    TEST_CHECK(rig_open(rig) == RIG_OK);
    check_rig_close_waits_for_no_writer(rig);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static void test_second_rig_open_stops_a_reader_waiting_to_publish(void)
{
    check_reader_waiting_to_publish_is_stopped(0);
}

static void test_second_rig_open_stops_a_reader_waiting_behind_a_thread(void)
{
    check_reader_waiting_to_publish_is_stopped(1);
}
#endif

/* Leaves descriptor 0 open on /dev/null.  Returns a copy of what was there,
 * or -1 when the test itself was started with descriptor 0 closed. */
static int save_fd0(void)
{
    int saved = dup(0);
    int null_fd;

    TEST_ASSERT(saved >= 0 || errno == EBADF);
    null_fd = open("/dev/null", O_RDONLY);
    TEST_ASSERT(null_fd >= 0);

    if (null_fd != 0)
    {
        TEST_ASSERT(dup2(null_fd, 0) == 0);
        close(null_fd);
    }

    return saved;
}

static void restore_fd0(int saved)
{
    if (saved >= 0)
    {
        TEST_ASSERT(dup2(saved, 0) == 0);
        close(saved);
    }
    else
    {
        close(0);
    }
}

/* An application that runs with descriptor 0 closed gets it for the next
 * socket it opens.  Closing the port closes that socket too. */
static void test_port_close_closes_a_socket_on_descriptor_0(void)
{
    hamlib_port_t port;
    int saved = save_fd0();
    int listener;

    memset(&port, 0, sizeof(port));
    port.type.rig = RIG_PORT_NETWORK;
    port.timeout = 200;
    snprintf(port.pathname, sizeof(port.pathname), "127.0.0.1:%d",
             bind_to_loopback(SOCK_STREAM, &listener));
    TEST_ASSERT(listen(listener, 1) == 0);

    close(0);
    TEST_ASSERT(port_open(&port) == RIG_OK);
    TEST_ASSERT_(port.fd == 0, "the socket got descriptor %d", port.fd);

    TEST_CHECK(port_close(&port, RIG_PORT_NETWORK) == RIG_OK);
    TEST_CHECK_(fcntl(0, F_GETFD) == -1 && errno == EBADF,
                "the socket on descriptor 0 was left open");
    TEST_CHECK(port.fd == -1);

    close(listener);
    restore_fd0(saved);
}

/* Answers each GRBL command the way a configured controller does. */
static void *run_fake_grbl(void *arg)
{
    static const char configured[] = "$1=255\r\n";
    /* Ends this thread when the rotator's socket is left open. */
    struct timeval timeout = { 2, 0 };
    struct pollfd listener = { .fd = *(int *) arg, .events = POLLIN };
    /* Linux gives accept() its descriptor when it is called, which could be
     * descriptor 0.  With the connection there, the rotator has its socket. */
    int fd = poll(&listener, 1, 5000) > 0
             ? accept(listener.fd, NULL, NULL) : -1;
    char request[64];

    if (fd >= 0)
    {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }

    while (fd >= 0 && read(fd, request, sizeof(request)) > 0)
    {
        /* The rotator drops what arrives before it has sent its command. */
        hl_usleep(100 * 1000);

        if (write(fd, configured, sizeof(configured) - 1) < 0)
        {
            break;
        }
    }

    if (fd >= 0) { close(fd); }

    return NULL;
}

/* The GRBL rotator opens its network port with network_open(), not
 * port_open(), so the port has no pipes, and closes it with port_close().
 * That closes the socket and nothing else, whether descriptor 0 is the
 * application's or the socket's. */
static void test_rot_close_closes_only_its_own_socket(void)
{
    int app_owns_fd0;

    for (app_owns_fd0 = 1; app_owns_fd0 >= 0; app_owns_fd0--)
    {
        int saved = save_fd0();
        pthread_t grbl;
        char path[32];
        int listener;
        int rot_fd;
        ROT *rot;

        snprintf(path, sizeof(path), "127.0.0.1:%d",
                 bind_to_loopback(SOCK_STREAM, &listener));
        TEST_ASSERT(listen(listener, 1) == 0);
        TEST_ASSERT(pthread_create(&grbl, NULL, run_fake_grbl, &listener) == 0);

        rot = rot_init(ROT_MODEL_GRBLTRK_NET);
        TEST_ASSERT(rot != NULL);
        TEST_ASSERT(rot_set_conf(rot, rot_token_lookup(rot, "rot_pathname"),
                                 path) == RIG_OK);

        if (!app_owns_fd0) { close(0); }

        TEST_ASSERT(rot_open(rot) == RIG_OK);
        rot_fd = ROTPORT(rot)->fd;
        TEST_CHECK_(app_owns_fd0 ? rot_fd > 0 : rot_fd == 0,
                    "the rotator's socket got descriptor %d", rot_fd);

        TEST_CHECK(rot_close(rot) == RIG_OK);

        if (app_owns_fd0)
        {
            TEST_CHECK_(fcntl(0, F_GETFD) != -1,
                        "the application's descriptor 0 was closed");
        }

        TEST_CHECK_(fcntl(rot_fd, F_GETFD) == -1 && errno == EBADF,
                    "the rotator's socket on descriptor %d was left open",
                    rot_fd);

        TEST_CHECK(rot_cleanup(rot) == RIG_OK);
        TEST_CHECK(pthread_join(grbl, NULL) == 0);
        close(listener);
        restore_fd0(saved);
    }
}

/* A pseudo-terminal stands in for a serial port; returns its master side. */
static int open_pty(const char **slave)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);

    if (master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0
            && (*slave = ptsname(master)) != NULL)
    {
        return master;
    }

    if (master >= 0) { close(master); }

    return -1;
}

/* rig_open() opens a hamlib_settings file it finds for the working directory
 * and keeps it open, which would take the descriptor the test counts on.  An
 * empty XDG_CONFIG_HOME has no such file.  Returns the old value, or NULL. */
static char *use_empty_config_home(char *dir)
{
    const char *old = getenv("XDG_CONFIG_HOME");
    char *saved = old ? strdup(old) : NULL;

    TEST_ASSERT(old == NULL || saved != NULL);
    strcpy(dir, "test_asyncio_config_XXXXXX");
    TEST_ASSERT(mkdtemp(dir) != NULL);
    TEST_ASSERT(setenv("XDG_CONFIG_HOME", dir, 1) == 0);
    return saved;
}

static void restore_config_home(const char *dir, char *saved)
{
    if (saved != NULL)
    {
        setenv("XDG_CONFIG_HOME", saved, 1);
        free(saved);
    }
    else
    {
        unsetenv("XDG_CONFIG_HOME");
    }

    rmdir(dir);
}

/* PTT and DCD on a serial port of their own are opened with ser_open(), not
 * port_open(), so the port has no pipes.  rig_close() closes that port and
 * nothing else, whether descriptor 0 is the application's or the port's. */
static void test_rig_close_closes_only_its_own_dcd_port(void)
{
    char config_home[64];
    char *saved_config_home = use_empty_config_home(config_home);
    int app_owns_fd0;

    for (app_owns_fd0 = 1; app_owns_fd0 >= 0; app_owns_fd0--)
    {
        const char *slave = NULL;
        int saved = save_fd0();
        int master;
        int dcd_fd;
        RIG *rig;

        master = open_pty(&slave);
        TEST_ASSERT(master > 0);

        rig = new_test_rig(0);
        TEST_ASSERT(rig != NULL);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "dcd_type"), "CTS")
                    == RIG_OK);
        TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "dcd_pathname"),
                                 slave) == RIG_OK);

        if (!app_owns_fd0) { close(0); }

        TEST_ASSERT(rig_open(rig) == RIG_OK);
        dcd_fd = DCDPORT(rig)->fd;
        TEST_CHECK_(app_owns_fd0 ? dcd_fd > 0 : dcd_fd == 0,
                    "the DCD port got descriptor %d", dcd_fd);

        TEST_CHECK(rig_close(rig) == RIG_OK);

        if (app_owns_fd0)
        {
            TEST_CHECK_(fcntl(0, F_GETFD) != -1,
                        "the application's descriptor 0 was closed");
        }

        TEST_CHECK_(fcntl(dcd_fd, F_GETFD) == -1 && errno == EBADF,
                    "the DCD port on descriptor %d was left open", dcd_fd);

        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
        close(master);
        restore_fd0(saved);
    }

    restore_config_home(config_home, saved_config_home);
}
#endif

TEST_LIST =
{
    { "sync_pipe_is_separate_from_active_routing",
      test_sync_pipe_is_separate_from_active_routing },
    { "reader_owns_port_only_while_running",
      test_reader_owns_port_only_while_running },
    { "reader_error_requires_active_transaction",
      test_reader_error_requires_active_transaction },
    { "backend_managed_port_keeps_its_reader",
      test_backend_managed_port_keeps_its_reader },
    { "backend_without_frame_reader_starts_no_reader",
      test_backend_without_frame_reader_starts_no_reader },
#ifndef __ANDROID__
    { "reader_stopped_while_logging_releases_debug_lock",
      test_reader_stopped_while_logging_releases_debug_lock },
    { "reader_stopped_in_a_cache_log_keeps_no_lock",
      test_reader_stopped_in_a_cache_log_keeps_no_lock },
    { "rig_close_stops_a_reader_waiting_in_an_event_callback",
      test_rig_close_stops_a_reader_waiting_in_an_event_callback },
    { "callback_cannot_open_its_own_rig",
      test_callback_cannot_open_its_own_rig },
    { "callback_cannot_close_its_own_rig",
      test_callback_cannot_close_its_own_rig },
    { "callback_cannot_clean_up_its_own_rig",
      test_callback_cannot_clean_up_its_own_rig },
#endif
    { "disabled_async_never_prepares_routing",
      test_disabled_async_never_prepares_routing },
    { "skip_init_never_prepares_routing",
      test_skip_init_never_prepares_routing },
    { "rig_close_with_skip_init_stops_the_reader",
      test_rig_close_with_skip_init_stops_the_reader },
    { "failed_reader_start_rolls_back_state",
      test_failed_reader_start_rolls_back_state },
    { "failed_morse_thread_start_rolls_back_state",
      test_failed_morse_thread_start_rolls_back_state },
    { "second_rig_open_stops_the_reader",
      test_second_rig_open_stops_the_reader },
#ifndef _WIN32
#ifndef __ANDROID__
    { "reader_stopped_while_publishing_keeps_no_lock",
      test_reader_stopped_while_publishing_keeps_no_lock },
    { "publisher_without_a_queue_is_not_in_rig_state",
      test_publisher_without_a_queue_is_not_in_rig_state },
    { "second_rig_open_stops_a_reader_waiting_to_publish",
      test_second_rig_open_stops_a_reader_waiting_to_publish },
    { "second_rig_open_stops_a_reader_waiting_behind_a_thread",
      test_second_rig_open_stops_a_reader_waiting_behind_a_thread },
#endif
    { "port_close_closes_a_socket_on_descriptor_0",
      test_port_close_closes_a_socket_on_descriptor_0 },
    { "rot_close_closes_only_its_own_socket",
      test_rot_close_closes_only_its_own_socket },
    { "rig_close_closes_only_its_own_dcd_port",
      test_rig_close_closes_only_its_own_dcd_port },
#endif
    { NULL, NULL }
};
