/*
 * FTX-1 Morse send against a scripted CAT peer, run without a radio.
 *
 * The FTX-1 plays CW from a keyer memory and waits for the transmitter to
 * go idle before it writes the next text.  A stop that arrives while that
 * TX query is outstanding waits for the rig lock the send holds; the send
 * must notice the stop when the answer comes back and not start playback.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#include <pthread.h>
#include <string.h>
#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "misc.h"

extern struct rig_caps ftx1_caps;

static int close_test_socket(int fd)
{
#ifdef _WIN32
    return closesocket((SOCKET) fd);
#else
    return close(fd);
#endif
}

static int read_test_socket(int fd, void *buffer, size_t length)
{
#ifdef _WIN32
    return recv((SOCKET) fd, buffer, (int) length, 0);
#else
    return (int) read(fd, buffer, length);
#endif
}

static int write_test_socket(int fd, const void *buffer, size_t length)
{
#ifdef _WIN32
    return send((SOCKET) fd, buffer, (int) length, 0);
#else
    return (int) write(fd, buffer, length);
#endif
}

/* A connected pair of sockets: the rig port and the peer playing the radio. */
static int open_test_connection(int sockets[2])
{
#ifdef _WIN32
    SOCKET listener, client, peer;
    struct sockaddr_in address;
    int address_length = sizeof(address);

    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (listener == INVALID_SOCKET)
    {
        return -1;
    }

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listener, (struct sockaddr *) &address, sizeof(address)) != 0
            || listen(listener, 1) != 0
            || getsockname(listener, (struct sockaddr *) &address,
                           &address_length) != 0)
    {
        closesocket(listener);
        return -1;
    }

    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (client == INVALID_SOCKET
            || connect(client, (struct sockaddr *) &address,
                       sizeof(address)) != 0)
    {
        closesocket(listener);
        return -1;
    }

    peer = accept(listener, NULL, NULL);
    closesocket(listener);

    if (peer == INVALID_SOCKET)
    {
        closesocket(client);
        return -1;
    }

    sockets[0] = (int) client;
    sockets[1] = (int) peer;
    return 0;
#else
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
#endif
}

/* The peer answers the keyer speed query at once and the TX query only
 * when the test lets it, and records every command it was sent. */
struct peer
{
    int fd;
    int got_tx_query;
    int answer_tx;
    int saw_playback;   /* a KM (write memory) or KY (play) command */
    char commands[512];
};

static void peer_record(struct peer *peer, const char *command)
{
    strncat(peer->commands, command,
            sizeof(peer->commands) - strlen(peer->commands) - 1);

    if (strncmp(command, "KM", 2) == 0 || strncmp(command, "KY", 2) == 0)
    {
        __atomic_store_n(&peer->saw_playback, 1, __ATOMIC_RELEASE);
    }
}

static void peer_answer(struct peer *peer, const char *command)
{
    const char *reply = NULL;
    int i;

    if (strcmp(command, "KS;") == 0)
    {
        reply = "KS020;";
    }
    else if (strcmp(command, "TX;") == 0)
    {
        __atomic_store_n(&peer->got_tx_query, 1, __ATOMIC_RELEASE);

        /* 5 s is far beyond what the test needs to issue the stop. */
        for (i = 0; i < 500 && !__atomic_load_n(&peer->answer_tx,
                __ATOMIC_ACQUIRE); i++)
        {
            hl_usleep(10 * 1000);
        }

        reply = "TX0;";    /* transmitter idle */
    }
    else if (strcmp(command, "ID;") == 0)
    {
        reply = "ID0840;";
    }

    if (reply != NULL)
    {
        write_test_socket(peer->fd, reply, strlen(reply));
    }
}

static void *run_peer(void *arg)
{
    struct peer *peer = arg;
    char command[128];
    size_t len = 0;

    for (;;)
    {
        char c;

        if (read_test_socket(peer->fd, &c, 1) != 1)
        {
            return NULL;
        }

        if (len < sizeof(command) - 1)
        {
            command[len++] = c;
        }

        if (c == ';')
        {
            command[len] = '\0';
            peer_record(peer, command);
            peer_answer(peer, command);
            len = 0;
        }
    }
}

static int stub_stop_morse(RIG *rig, vfo_t vfo)
{
    (void) rig;
    (void) vfo;
    return RIG_OK;
}

struct send_run
{
    RIG *rig;
    int send_rc;
    int done;
};

static void *send_e(void *arg)
{
    struct send_run *run = arg;

    run->send_rc = run->rig->caps->send_morse(run->rig, RIG_VFO_CURR, "E");
    __atomic_store_n(&run->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int flag_set(const int *flag)
{
    int i;

    for (i = 0; i < 500 && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static void test_a_stop_during_the_tx_query_prevents_playback(void)
{
    static struct rig_caps caps;
    struct peer peer = { 0 };
    struct send_run run = { 0 };
    pthread_t peer_thread, send_thread;
    int sockets[2];
    RIG *rig;

    TEST_ASSERT(open_test_connection(sockets) == 0);
    rig = rig_init(RIG_MODEL_FTX1);
    TEST_ASSERT(rig != NULL);
    /* The stop must only mark the send; over the one socket its own
     * KY00; command would collide with the send's outstanding query, as
     * the rig lock prevents on a real connection. */
    caps = *rig->caps;
    caps.stop_morse = stub_stop_morse;
    rig->caps = &caps;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 3000;
    RIGPORT(rig)->retry = 0;
    /* rig_stop_morse() serves only an open rig; the port is set up by hand. */
    STATE(rig)->comm_state = 1;
    peer.fd = sockets[1];
    TEST_ASSERT(pthread_create(&peer_thread, NULL, run_peer, &peer) == 0);

    run.rig = rig;
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_e, &run) == 0);
    TEST_ASSERT_(flag_set(&peer.got_tx_query), "the send asked whether TX is on");
    TEST_CHECK(rig_stop_morse(rig, RIG_VFO_CURR) == RIG_OK);
    __atomic_store_n(&peer.answer_tx, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(flag_set(&run.done), "the send returns within 5 s");
    pthread_join(send_thread, NULL);
    TEST_CHECK_(run.send_rc == RIG_OK, "the stopped send returned %d", run.send_rc);
    TEST_CHECK_(!__atomic_load_n(&peer.saw_playback, __ATOMIC_ACQUIRE),
                "no keyer memory was written or played after the stop");
    TEST_MSG("commands: %s", peer.commands);

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(peer_thread, NULL);
    close_test_socket(sockets[1]);
}

TEST_LIST =
{
    { "a_stop_during_the_tx_query_prevents_playback",
      test_a_stop_during_the_tx_query_prevents_playback },
    { NULL, NULL }
};
