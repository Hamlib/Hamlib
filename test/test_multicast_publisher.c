/*
 * Tests of multicast worker lifetimes and I/O failures. On POSIX the
 * program is built with its own copy of src/network.c, which calls the hooks
 * below in place of send(), setsockopt(), rig_monotonic_ms(), hl_usleep(),
 * pthread_create() and pthread_join().
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "hamlib/config.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#ifndef _WIN32
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

/* Before the Hamlib headers: rig.h defines token_t, which a system header
 * that acutest.h includes declares too (macOS). */
#include "acutest.h"

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "network.h"
#include "misc.h"
#include "test_debug.h"

#ifndef _WIN32
#include "multicast_test_hooks.h"

struct spectrum_writer
{
    RIG *rig;
    unsigned char level;
    int refused;
    int waiting;
    int status;
};

static _Thread_local struct spectrum_writer *current_writer;

/* The longest socket buffer the "system" grants; 0 for any. */
static int largest_buffer;
/* The clock of the code under test stands still unless that code sleeps. */
static int clock_is_controlled;
static int64_t clock_ms;
/* With the controlled clock: send() fails until this time. */
static int64_t room_comes_at_ms;
static int64_t last_send_at_ms;
/* Set once the publisher is stopped; send() is not to be called after. */
static int queue_is_closed;
static int sends_to_closed_queue;
/* A writer that sleeps for room stays there until the thread that stops the
 * publisher sleeps as well: it waits for that writer then. */
static int writer_is_held;
static pthread_t writer_thread;
static int writer_thread_known;
static pthread_t stopping_thread;
static int writer_sleeps;
static int writer_let_go;
/* Whether a new thread waits, before it runs anything, for the one that made
 * it to join it. */
static int new_thread_is_held;
static int thread_let_go;
static void *(*held_routine)(void *);
static void *held_arg;

static void reset_hooks(void)
{
    __atomic_store_n(&queue_is_closed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sends_to_closed_queue, 0, __ATOMIC_RELEASE);
    largest_buffer = 0;
    clock_is_controlled = 0;
    clock_ms = 0;
    room_comes_at_ms = 0;
    last_send_at_ms = -1;
    writer_is_held = 0;
    __atomic_store_n(&writer_thread_known, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&writer_sleeps, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&writer_let_go, 0, __ATOMIC_RELEASE);
    new_thread_is_held = 0;
    __atomic_store_n(&thread_let_go, 0, __ATOMIC_RELEASE);
}

static int wait_for(const int *flag)
{
    int i;

    for (i = 0; i < 5000 && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(1000);
    }

    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static void *held_thread(void *arg)
{
    (void) arg;

    while (!__atomic_load_n(&thread_let_go, __ATOMIC_ACQUIRE))
    {
        hl_usleep(1000);
    }

    return held_routine(held_arg);
}

int multicast_test_pthread_create(pthread_t *thread,
                                  const pthread_attr_t *attr,
                                  void *(*routine)(void *), void *arg)
{
    if (!new_thread_is_held)
    {
        return pthread_create(thread, attr, routine, arg);
    }

    held_routine = routine;
    held_arg = arg;
    return pthread_create(thread, attr, held_thread, NULL);
}

int multicast_test_pthread_join(pthread_t thread, void **result)
{
    __atomic_store_n(&thread_let_go, 1, __ATOMIC_RELEASE);
    return pthread_join(thread, result);
}

ssize_t multicast_test_send(int fd, const void *data, size_t length, int flags)
{
    if (__atomic_load_n(&queue_is_closed, __ATOMIC_ACQUIRE))
    {
        __atomic_fetch_add(&sends_to_closed_queue, 1, __ATOMIC_ACQ_REL);
    }

    if (current_writer && !__atomic_load_n(&writer_let_go, __ATOMIC_ACQUIRE))
    {
        current_writer->refused = 1;
        errno = EAGAIN;
        return -1;
    }

    if (clock_is_controlled)
    {
        last_send_at_ms = clock_ms;

        if (clock_ms < room_comes_at_ms)
        {
            errno = ENOBUFS;
            return -1;
        }
    }

    return send(fd, data, length, flags);
}

int multicast_test_setsockopt(int fd, int level, int name, const void *value,
                              socklen_t length)
{
    if (largest_buffer != 0 && level == SOL_SOCKET
            && (name == SO_SNDBUF || name == SO_RCVBUF)
            && *(const int *) value > largest_buffer)
    {
        errno = ENOBUFS;
        return -1;
    }

    return setsockopt(fd, level, name, value, length);
}

int64_t multicast_test_monotonic_ms(void)
{
    /* Holding a writer at its retry must not consume its one-second budget. */
    if (current_writer)
    {
        return 0;
    }

    return clock_is_controlled ? clock_ms : rig_monotonic_ms();
}

int multicast_test_usleep(rig_useconds_t usec)
{
    if (writer_is_held && pthread_equal(pthread_self(), stopping_thread))
    {
        __atomic_store_n(&writer_let_go, 1, __ATOMIC_RELEASE);
        return hl_usleep(usec);
    }

    if ((current_writer && current_writer->refused)
            || (writer_is_held
                && __atomic_load_n(&writer_thread_known, __ATOMIC_ACQUIRE)
                && pthread_equal(pthread_self(), writer_thread)))
    {
        int *waiting = current_writer ? &current_writer->waiting : &writer_sleeps;

        __atomic_store_n(waiting, 1, __ATOMIC_RELEASE);

        while (!__atomic_load_n(&writer_let_go, __ATOMIC_ACQUIRE))
        {
            hl_usleep(1000);
        }

        return 0;
    }

    if (!clock_is_controlled)
    {
        return hl_usleep(usec);
    }

    clock_ms += (usec + 999) / 1000;
    return 0;
}

/* A rig whose publisher sends to *listener, a UDP socket on the loopback. */
static RIG *rig_with_publisher(int *listener)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    struct sockaddr_in addr;
    socklen_t length = sizeof(addr);
    struct timeval limit = { 5, 0 };

    TEST_ASSERT(rig != NULL);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    *listener = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT(*listener >= 0);
    TEST_ASSERT(bind(*listener, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    TEST_ASSERT(getsockname(*listener, (struct sockaddr *) &addr, &length) == 0);
    TEST_ASSERT(setsockopt(*listener, SOL_SOCKET, SO_RCVTIMEO, &limit,
                           sizeof(limit)) == 0);
    TEST_ASSERT(network_multicast_publisher_start(rig, "127.0.0.1",
                ntohs(addr.sin_port), RIG_MULTICAST_TRANSCEIVE) == RIG_OK);
    return rig;
}

/* Whether the publisher sends a snapshot within the listener's time limit. */
static int snapshot_arrives(int listener)
{
    char snapshot[16];

    return recv(listener, snapshot, sizeof(snapshot), 0) > 0;
}

/* The poll thread publishes while rig_open() waits for it and once more
 * before it ends, and it is joined, not cancelled.  So a record that the
 * queue does not take has to be given up. */
static void test_writer_gives_up_a_record_the_queue_does_not_take(void)
{
    int listener;
    RIG *rig;
    int status;

    reset_hooks();
    rig = rig_with_publisher(&listener);
    clock_is_controlled = 1;
    room_comes_at_ms = INT64_MAX;
    /* A writer that waits for ever ends the process. */
    alarm(5);
    status = network_publish_rig_transceive_data(rig);
    alarm(0);
    TEST_CHECK(status == -RIG_EIO);
    TEST_CHECK_(clock_ms == 1000, "given up after %d ms", (int) clock_ms);

    /* Room that comes just after the time is over is not used any more. */
    clock_ms = 0;
    room_comes_at_ms = 1001;
    TEST_CHECK(network_publish_rig_transceive_data(rig) == -RIG_EIO);
    TEST_CHECK_(last_send_at_ms < 1000, "a record was sent after %d ms",
                (int) last_send_at_ms);

    /* A short lack of room loses nothing. */
    clock_ms = 0;
    room_comes_at_ms = 50;
    TEST_CHECK(network_publish_rig_transceive_data(rig) == RIG_OK);
    TEST_CHECK(clock_ms == 50);
    clock_is_controlled = 0;
    TEST_CHECK_(snapshot_arrives(listener), "the record was not published");

    TEST_CHECK(network_multicast_publisher_stop(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static int writer_status;

static void *publish_one_record(void *arg)
{
    writer_thread = pthread_self();
    __atomic_store_n(&writer_thread_known, 1, __ATOMIC_RELEASE);
    writer_status = network_publish_rig_transceive_data((RIG *) arg);
    return NULL;
}

#ifndef __ANDROID__
#define SPECTRUM_LINE_LENGTH 1024

static int publish_spectrum(RIG *rig, unsigned char level)
{
    unsigned char data[SPECTRUM_LINE_LENGTH];
    struct rig_spectrum_line line =
    {
        .data_level_max = 160,
        .spectrum_data_length = sizeof(data),
        .spectrum_data = data,
    };

    memset(data, level, sizeof(data));
    return network_publish_rig_spectrum_data(rig, &line);
}

static void *publish_while_full(void *arg)
{
    struct spectrum_writer *writer = arg;

    current_writer = writer;
    writer->status = publish_spectrum(writer->rig, writer->level);
    return NULL;
}

/* Each writer reaches its own retry after EAGAIN. Cancelling one must not
 * strand a writer reference or corrupt the next complete spectrum line. */
static void check_cancel_waiting_writer(int behind_writer)
{
    int listener;
    RIG *rig;
    struct spectrum_writer first = { .level = 0x22, .status = -RIG_EIO };
    struct spectrum_writer target = { .level = 0x11 };
    pthread_t peer;
    pthread_t thread;
    void *result;
    char packet[HAMLIB_MAX_SNAPSHOT_PACKET_SIZE];
    char marker[2 * SPECTRUM_LINE_LENGTH + 3];
    ssize_t length;

    reset_hooks();
    rig = rig_with_publisher(&listener);
    first.rig = target.rig = rig;

    alarm(20);

    if (behind_writer)
    {
        TEST_ASSERT(pthread_create(&peer, NULL, publish_while_full, &first) == 0);
        TEST_CHECK_(wait_for(&first.waiting), "first writer missed its retry");
    }

    TEST_ASSERT(pthread_create(&thread, NULL, publish_while_full, &target) == 0);
    TEST_CHECK_(wait_for(&target.waiting), "target writer missed its retry");
    TEST_CHECK(pthread_cancel(thread) == 0);
    TEST_ASSERT(pthread_join(thread, &result) == 0);
    TEST_CHECK(result == PTHREAD_CANCELED);

    __atomic_store_n(&writer_let_go, 1, __ATOMIC_RELEASE);

    if (behind_writer)
    {
        TEST_ASSERT(pthread_join(peer, NULL) == 0);
        TEST_CHECK(first.status == RIG_OK);
    }
    else
    {
        TEST_CHECK(publish_spectrum(rig, first.level) == RIG_OK);
    }

    length = recv(listener, packet, sizeof(packet) - 1, 0);

    if (TEST_CHECK(length > 0))
    {
        packet[length] = '\0';
        marker[0] = '"';
        memset(marker + 1, '2', 2 * SPECTRUM_LINE_LENGTH);
        marker[sizeof(marker) - 2] = '"';
        marker[sizeof(marker) - 1] = '\0';
        TEST_CHECK_(strstr(packet, marker) != NULL, "damaged spectrum line");
    }

    TEST_CHECK(network_multicast_publisher_stop(rig) == RIG_OK);
    alarm(0);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static void test_cancel_writer_waiting_for_room(void)
{
    check_cancel_waiting_writer(0);
}

static void test_cancel_writer_waiting_behind_another(void)
{
    check_cancel_waiting_writer(1);
}
#endif

/* A stop closes the queue, and what the application opens next can get the
 * same descriptor numbers.  A thread that waits for room in the queue must
 * have left before that, or its next attempt goes to a foreign socket.  The
 * writer sleeps here until the stop waits for it, and the clock stands still,
 * so it is the stop that makes it give up. */
static void test_stop_waits_for_a_writer_before_it_closes_the_queue(void)
{
    int listener;
    RIG *rig;
    pthread_t writer;
    int foreign[2];
    char record[16];
    int status;

    reset_hooks();
    rig = rig_with_publisher(&listener);
    /* The publisher thread runs before it is stopped. */
    TEST_ASSERT(network_publish_rig_transceive_data(rig) == RIG_OK);
    TEST_ASSERT_(snapshot_arrives(listener), "the record was not published");
    clock_is_controlled = 1;
    room_comes_at_ms = INT64_MAX;
    stopping_thread = pthread_self();
    writer_is_held = 1;
    TEST_ASSERT(pthread_create(&writer, NULL, publish_one_record, rig) == 0);
    TEST_ASSERT_(wait_for(&writer_sleeps), "the writer did not have to wait");
    /* A stop that waits for ever ends the process. */
    alarm(5);
    status = network_multicast_publisher_stop(rig);
    alarm(0);
    __atomic_store_n(&queue_is_closed, 1, __ATOMIC_RELEASE);
    TEST_CHECK(status == RIG_OK);
    TEST_CHECK_(__atomic_load_n(&writer_let_go, __ATOMIC_ACQUIRE),
                "the stop did not wait for the writer");
    /* What a writer still sends now arrives at one of these. */
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_DGRAM, 0, foreign) == 0);
    room_comes_at_ms = 0;
    __atomic_store_n(&writer_let_go, 1, __ATOMIC_RELEASE);
    TEST_ASSERT(pthread_join(writer, NULL) == 0);
    TEST_CHECK(writer_status == -RIG_EIO);
    TEST_CHECK_(clock_ms == 0, "the writer gave up for lack of time");
    TEST_CHECK_(__atomic_load_n(&sends_to_closed_queue, __ATOMIC_ACQUIRE) == 0,
                "the writer used the queue after it was closed");
    TEST_CHECK_(recv(foreign[0], record, sizeof(record), MSG_DONTWAIT) < 0
                && recv(foreign[1], record, sizeof(record), MSG_DONTWAIT) < 0,
                "a record went to a socket of the application");
    close(foreign[0]);
    close(foreign[1]);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static int hold_writer_in_log;
static int writer_in_log;

static int hold_dropped_record_log(enum rig_debug_level_e level, rig_ptr_t arg,
                                   const char *fmt, va_list ap)
{
    (void) level;
    (void) arg;
    (void) ap;

    if (strstr(fmt, "took no record") != NULL)
    {
        __atomic_store_n(&writer_in_log, 1, __ATOMIC_RELEASE);

        while (__atomic_load_n(&hold_writer_in_log, __ATOMIC_ACQUIRE))
        {
            hl_usleep(1000);
        }
    }

    return 0;
}

/* A writer reports the record it dropped once it has left the publisher, so
 * a log callback that takes its time does not keep a stop waiting. */
static void test_stop_does_not_wait_for_a_writer_that_logs(void)
{
    int listener;
    RIG *rig;
    pthread_t writer;
    int status;

    reset_hooks();
    __atomic_store_n(&writer_in_log, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&hold_writer_in_log, 1, __ATOMIC_RELEASE);
    rig = rig_with_publisher(&listener);
    /* The publisher thread runs before it is stopped. */
    TEST_ASSERT(network_publish_rig_transceive_data(rig) == RIG_OK);
    TEST_ASSERT_(snapshot_arrives(listener), "the record was not published");
    /* The stop logs nothing at this level: the writer holds the debug lock. */
    rig_set_debug(RIG_DEBUG_ERR);
    rig_set_debug_callback(hold_dropped_record_log, NULL);
    clock_is_controlled = 1;
    room_comes_at_ms = INT64_MAX;
    TEST_ASSERT(pthread_create(&writer, NULL, publish_one_record, rig) == 0);
    TEST_ASSERT_(wait_for(&writer_in_log), "no dropped record was logged");
    clock_is_controlled = 0;
    /* A stop that waits for the writer ends the process. */
    alarm(5);
    status = network_multicast_publisher_stop(rig);
    alarm(0);
    TEST_CHECK(status == RIG_OK);
    __atomic_store_n(&hold_writer_in_log, 0, __ATOMIC_RELEASE);
    TEST_ASSERT(pthread_join(writer, NULL) == 0);
    TEST_CHECK(writer_status == -RIG_EIO);
    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

/* A system can refuse the long queue and leave a default that is shorter than
 * a record (macOS).  A queue for one record still publishes. */
static void test_publisher_starts_where_a_long_queue_is_refused(void)
{
    int listener;
    RIG *rig;

    reset_hooks();
    largest_buffer = 4096;
    rig = rig_with_publisher(&listener);
    largest_buffer = 0;
    TEST_CHECK(network_publish_rig_transceive_data(rig) == RIG_OK);
    TEST_CHECK_(snapshot_arrives(listener), "the record was not published");
    TEST_CHECK(network_multicast_publisher_stop(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

/* A stop can come before the publisher thread has run, and has to end that
 * thread all the same: here the thread runs only once the stop waits for
 * it. */
static void test_publisher_stopped_before_its_thread_runs_ends(void)
{
    int listener;
    RIG *rig;
    int status;

    reset_hooks();
    new_thread_is_held = 1;
    rig = rig_with_publisher(&listener);
    new_thread_is_held = 0;
    TEST_CHECK_(!__atomic_load_n(&thread_let_go, __ATOMIC_ACQUIRE),
                "the thread was not held");
    /* A stop that waits for the thread for ever ends the process. */
    alarm(5);
    status = network_multicast_publisher_stop(rig);
    alarm(0);
    TEST_CHECK(status == RIG_OK);
    TEST_CHECK_(__atomic_load_n(&thread_let_go, __ATOMIC_ACQUIRE),
                "the stop did not wait for the thread");
    TEST_CHECK(STATE(rig)->multicast_publisher_priv_data == NULL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}

static void test_receiver_stopped_before_its_thread_runs(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    reset_hooks();
    new_thread_is_held = 1;
    TEST_ASSERT(network_multicast_receiver_start(rig, "239.255.0.1", 0) == RIG_OK);
    new_thread_is_held = 0;
    TEST_CHECK(__atomic_load_n(&STATE(rig)->multicast_receiver_run,
                               __ATOMIC_ACQUIRE));
    TEST_CHECK(!__atomic_load_n(&thread_let_go, __ATOMIC_ACQUIRE));
    alarm(5);
    TEST_CHECK(network_multicast_receiver_stop(rig) == RIG_OK);
    alarm(0);
    TEST_CHECK(__atomic_load_n(&thread_let_go, __ATOMIC_ACQUIRE));
    TEST_CHECK(!STATE(rig)->multicast_receiver_run);
    TEST_CHECK(STATE(rig)->multicast_receiver_priv_data == NULL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}
#else
#include "asyncpipe.h"

static int pipe_error_logs;

static int count_pipe_errors(enum rig_debug_level_e level, rig_ptr_t arg,
                             const char *fmt, va_list ap)
{
    (void) arg;
    (void) fmt;
    (void) ap;

    if (level == RIG_DEBUG_ERR)
    {
        pipe_error_logs++;
    }

    return 0;
}

static void test_pipe_error_is_returned_without_logging(void)
{
    hamlib_async_pipe_t *pipe;
    unsigned char data = 1;
    ssize_t result;
    int error = 0;

    TEST_ASSERT(async_pipe_create(&pipe, 4096, 1000) == RIG_OK);
    TEST_ASSERT(CloseHandle(pipe->read));
    pipe->read = NULL;
    pipe_error_logs = 0;
    rig_set_debug(RIG_DEBUG_ERR);
    rig_set_debug_callback(count_pipe_errors, NULL);
    result = async_pipe_write_quiet(pipe, &data, 1, 1000, &error);
    rig_set_debug_callback(NULL, NULL);
    test_debug_init();
    TEST_CHECK(result == -RIG_EIO);
    TEST_CHECK(error != 0);
    TEST_CHECK(pipe_error_logs == 0);
    async_pipe_close(pipe);
}

static void test_full_pipe_releases_overlapped_write(void)
{
    hamlib_async_pipe_t *pipe;
    unsigned char data[4096] = { 0 };
    ssize_t result;
    int error;
    int i;

    TEST_ASSERT(async_pipe_create(&pipe, sizeof(data), 1000) == RIG_OK);

    /* The system may round up the pipe quota. Leave its reader idle. */
    for (i = 0; i < 16; i++)
    {
        result = async_pipe_write_quiet(pipe, data, sizeof(data), 0, &error);

        if (result < 0)
        {
            break;
        }

        TEST_CHECK(result == sizeof(data));
    }

    TEST_CHECK(result == -RIG_ETIMEOUT);
    TEST_CHECK(error == ERROR_OPERATION_ABORTED);
    TEST_CHECK(HasOverlappedIoCompleted(&pipe->write_overlapped));
    async_pipe_close(pipe);
}
#endif

TEST_LIST =
{
#ifdef _WIN32
    { "pipe_error_is_returned_without_logging",
      test_pipe_error_is_returned_without_logging },
    { "full_pipe_releases_overlapped_write",
      test_full_pipe_releases_overlapped_write },
#else
    { "receiver_stopped_before_its_thread_runs",
      test_receiver_stopped_before_its_thread_runs },
    { "writer_gives_up_a_record_the_queue_does_not_take",
      test_writer_gives_up_a_record_the_queue_does_not_take },
#ifndef __ANDROID__
    { "cancel_writer_waiting_for_room", test_cancel_writer_waiting_for_room },
    { "cancel_writer_waiting_behind_another",
      test_cancel_writer_waiting_behind_another },
#endif
    { "stop_waits_for_a_writer_before_it_closes_the_queue",
      test_stop_waits_for_a_writer_before_it_closes_the_queue },
    { "stop_does_not_wait_for_a_writer_that_logs",
      test_stop_does_not_wait_for_a_writer_that_logs },
    { "publisher_starts_where_a_long_queue_is_refused",
      test_publisher_starts_where_a_long_queue_is_refused },
    { "publisher_stopped_before_its_thread_runs_ends",
      test_publisher_stopped_before_its_thread_runs_ends },
#endif
    { NULL, NULL }
};
