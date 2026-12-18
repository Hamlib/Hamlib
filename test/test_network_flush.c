/*
 * Hamlib network_flush2() tests, run over a local socket pair.
 *
 * network_flush2() drains what is waiting on a network port into the
 * caller's buffer.  However much is waiting, it stays inside that buffer and
 * leaves room for the terminating NUL.  With no room at all it consumes
 * nothing.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#ifndef HAVE_SOCKETPAIR

static void test_requires_socketpair(void)
{
    TEST_MSG("socketpair() is not available on this host");
}

TEST_LIST =
{
    { "requires_socketpair", test_requires_socketpair },
    { NULL, NULL }
};

#else

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "network.h"

#define FLUSH_BUFFER_SIZE 64

/* Queues pending bytes on a network port and flushes them into a heap
 * buffer of FLUSH_BUFFER_SIZE, so that a write past it is caught by ASan. */
static void check_flush(size_t pending)
{
    static unsigned char stopset[] = ";";
    char data[FLUSH_BUFFER_SIZE * 2];
    hamlib_port_t port;
    int sockets[2];
    char *buf;
    int len;
    /* What fits, leaving room for the NUL. */
    size_t expected = pending < FLUSH_BUFFER_SIZE ? pending : FLUSH_BUFFER_SIZE - 1;

    TEST_ASSERT(pending <= sizeof(data));
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    memset(data, 'A', sizeof(data));
    TEST_ASSERT(write(sockets[1], data, pending) == (ssize_t) pending);

    memset(&port, 0, sizeof(port));
    port.fd = sockets[0];
    port.type.rig = RIG_PORT_NETWORK;
    port.timeout = 100;
    buf = malloc(FLUSH_BUFFER_SIZE);
    TEST_ASSERT(buf != NULL);

    len = network_flush2(&port, stopset, buf, FLUSH_BUFFER_SIZE);

    TEST_CHECK_(len == (int) expected, "returned %d for %zu pending bytes, expected %zu",
                len, pending, expected);
    TEST_CHECK_(memchr(buf, '\0', expected) == NULL,
                "buffer ends before %zu bytes", expected);
    TEST_CHECK_(buf[expected] == '\0', "no NUL at index %zu", expected);

    free(buf);
    close(sockets[0]);
    close(sockets[1]);
}

/* With no room to store anything, nothing is read and nothing is reported as
 * consumed: the pending bytes are still there for the next read. */
static void test_empty_buffer_consumes_nothing(void)
{
    static unsigned char stopset[] = ";";
    char pending[4] = "ABCD";
    char got[sizeof(pending)];
    hamlib_port_t port;
    int sockets[2];
    char buf[1];

    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    TEST_ASSERT(write(sockets[1], pending, sizeof(pending)) == (ssize_t) sizeof(pending));

    memset(&port, 0, sizeof(port));
    port.fd = sockets[0];
    port.type.rig = RIG_PORT_NETWORK;
    port.timeout = 100;

    TEST_CHECK(network_flush2(&port, stopset, buf, 0) == 0);
    TEST_CHECK(network_flush2(&port, stopset, NULL, -1) == 0);
    TEST_CHECK(read(sockets[0], got, sizeof(got)) == (ssize_t) sizeof(got));
    TEST_CHECK(memcmp(got, pending, sizeof(pending)) == 0);

    close(sockets[0]);
    close(sockets[1]);
}

static void test_less_than_the_buffer(void)
{
    check_flush(FLUSH_BUFFER_SIZE / 2);
}

static void test_exactly_the_buffer_size(void)
{
    check_flush(FLUSH_BUFFER_SIZE);
}

static void test_more_than_the_buffer(void)
{
    check_flush(FLUSH_BUFFER_SIZE * 2);
}

TEST_LIST =
{
    { "less_than_the_buffer", test_less_than_the_buffer },
    { "exactly_the_buffer_size", test_exactly_the_buffer_size },
    { "more_than_the_buffer", test_more_than_the_buffer },
    { "empty_buffer_consumes_nothing", test_empty_buffer_consumes_nothing },
    { NULL, NULL }
};

#endif
