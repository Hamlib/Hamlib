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
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#endif

#include "hamlib/port.h"
#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "event.h"
#include "iofunc.h"
#include "misc.h"
#include "rig_internal.h"

/* A private model number avoids loading or modifying a production backend. */
#define TEST_ASYNC_MODEL RIG_MAKE_MODEL(RIG_DUMMY, 999)
#define TEST_FRAME_BYTE 0x5a
#define TEST_ASYNC_FRAME_BYTE 0xa5

static int backend_opened_in_direct_mode;
static int backend_closed_in_direct_mode;
static int frame_sent;
/* Set by a test once rig_open() has returned; read by the reader thread. */
static int reader_logs_error;
/* Set by a test: the reader receives one frame that is not a reply. */
static int reader_gets_async_frame;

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

static int stub_process_async_frame(RIG *rig, size_t frame_length,
                                    const unsigned char *frame)
{
    (void) rig;
    (void) frame_length;
    (void) frame;
    /* A frequency change from the rig, which goes into the cache. */
    return rig_fire_freq_event(rig, RIG_VFO_A, 14074000);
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

/* Bionic cannot cancel a thread, and Hamlib does not try to there. */
#ifndef __ANDROID__
static pthread_t test_thread;
static int hold_reader_log;
static int reader_in_log;
static int log_returned;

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
    pthread_t logger;
    int i;

    TEST_ASSERT(rig != NULL);
    test_thread = pthread_self();
    /* Only error messages reach the callback. */
    rig_set_debug(RIG_DEBUG_ERR);
    rig_set_debug_callback(hold_reader_in_log, NULL);
    __atomic_store_n(&hold_reader_log, 1, __ATOMIC_RELEASE);
    /* The reader has no frame to deliver, it only waits. */
    frame_sent = 1;

    TEST_ASSERT(rig_open(rig) == RIG_OK);

    /* Only now: rig_open() logs too, and would wait for the held lock. */
    __atomic_store_n(&reader_logs_error, 1, __ATOMIC_RELEASE);

    for (i = 0; i < 5000 && !__atomic_load_n(&reader_in_log, __ATOMIC_ACQUIRE);
            i++)
    {
        hl_usleep(1000);
    }

    TEST_ASSERT_(__atomic_load_n(&reader_in_log, __ATOMIC_ACQUIRE),
                 "the reader logged no error");

    TEST_CHECK(rig_close(rig) == RIG_OK);
    __atomic_store_n(&hold_reader_log, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&reader_logs_error, 0, __ATOMIC_RELEASE);

    TEST_ASSERT(pthread_create(&logger, NULL, log_one_error, NULL) == 0);

    for (i = 0; i < 5000 && !__atomic_load_n(&log_returned, __ATOMIC_ACQUIRE);
            i++)
    {
        hl_usleep(1000);
    }

    /* Nothing below may log while the lock is lost. */
    TEST_ASSERT_(__atomic_load_n(&log_returned, __ATOMIC_ACQUIRE),
                 "rig_debug() hangs once the reader was stopped while logging");
    TEST_CHECK(pthread_join(logger, NULL) == 0);

    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

static int reader_cancelled_in_log;
static int close_returned;

/* Cancels the reader inside the first message it logs under the cache lock,
 * as a stop arriving right then would. */
static int cancel_reader_in_cache_log(enum rig_debug_level_e level,
                                      rig_ptr_t arg, const char *fmt, va_list ap)
{
    (void) level;
    (void) arg;
    (void) ap;

    if (!pthread_equal(pthread_self(), test_thread)
            && strstr(fmt, "current_vfo=") != NULL
            && !__atomic_exchange_n(&reader_cancelled_in_log, 1,
                                    __ATOMIC_ACQ_REL))
    {
        pthread_cancel(pthread_self());
        pthread_testcancel();
    }

    return 0;
}

static void *close_rig(void *arg)
{
    rig_close((RIG *) arg);
    __atomic_store_n(&close_returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* A cancelled thread keeps the locks it holds.  The reader handles a frame
 * under the cache lock and others, so a stop must not end it there, or
 * rig_close() would wait for that lock for ever. */
static void test_reader_stopped_while_handling_a_frame_keeps_no_lock(void)
{
    RIG *rig = new_test_rig(1);
    pthread_t closer;
    int i;

    TEST_ASSERT(rig != NULL);
    test_thread = pthread_self();
    frame_sent = 1;
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    /* The cache logs under its lock only at this level. */
    rig_set_debug(RIG_DEBUG_CACHE);
    rig_set_debug_callback(cancel_reader_in_cache_log, NULL);
    __atomic_store_n(&reader_gets_async_frame, 1, __ATOMIC_RELEASE);

    for (i = 0; i < 5000
            && !__atomic_load_n(&reader_cancelled_in_log, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(1000);
    }

    TEST_ASSERT_(__atomic_load_n(&reader_cancelled_in_log, __ATOMIC_ACQUIRE),
                 "the reader logged nothing under the cache lock");

    /* On its own thread, so that a hang fails the test instead of stopping it. */
    TEST_ASSERT(pthread_create(&closer, NULL, close_rig, rig) == 0);

    for (i = 0; i < 5000 && !__atomic_load_n(&close_returned, __ATOMIC_ACQUIRE);
            i++)
    {
        hl_usleep(1000);
    }

    TEST_ASSERT_(__atomic_load_n(&close_returned, __ATOMIC_ACQUIRE),
                 "rig_close() hangs once the reader was stopped while handling a frame");
    TEST_CHECK(pthread_join(closer, NULL) == 0);

    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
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
        /* -1 when the test itself was started with descriptor 0 closed. */
        int saved = dup(0);
        int null_fd;
        int master;
        int dcd_fd;
        RIG *rig;

        TEST_ASSERT(saved >= 0 || errno == EBADF);
        null_fd = open("/dev/null", O_RDONLY);
        TEST_ASSERT(null_fd >= 0);

        if (null_fd != 0)
        {
            TEST_ASSERT(dup2(null_fd, 0) == 0);
            close(null_fd);
        }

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

    restore_config_home(config_home, saved_config_home);
}
#endif

TEST_LIST =
{
    { "sync_pipe_is_separate_from_active_routing",
      test_sync_pipe_is_separate_from_active_routing },
    { "reader_owns_port_only_while_running",
      test_reader_owns_port_only_while_running },
#ifndef __ANDROID__
    { "reader_stopped_while_logging_releases_debug_lock",
      test_reader_stopped_while_logging_releases_debug_lock },
    { "reader_stopped_while_handling_a_frame_keeps_no_lock",
      test_reader_stopped_while_handling_a_frame_keeps_no_lock },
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
    { "rig_close_closes_only_its_own_dcd_port",
      test_rig_close_closes_only_its_own_dcd_port },
#endif
    { NULL, NULL }
};
