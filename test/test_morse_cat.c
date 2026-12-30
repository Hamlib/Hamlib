/*
 * Backend Morse sends against a scripted CAT peer, run without a radio.
 *
 * A backend that waits for the radio while it sends (the FTX-1 for its
 * transmitter to go idle, a Kenwood for room in its keyer buffer) holds
 * the rig lock.  A stop that arrives meanwhile waits for that lock; the
 * send must notice the stop after each exchange with the radio and send
 * nothing more, so no text or playback goes out ahead of the stop.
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
    WSADATA wsa_data;

    /* Nothing here opens a rig, which is what would otherwise start
     * Winsock for the process. */
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        return -1;
    }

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

    if (client == INVALID_SOCKET)
    {
        closesocket(listener);
        return -1;
    }

    if (connect(client, (struct sockaddr *) &address, sizeof(address)) != 0)
    {
        closesocket(client);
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

/* The peer answers each command from its reply table, and records every
 * command it was sent.  The first reply to one command, hold, is held
 * back until the test sets answer.  Any command starting with forbidden
 * after the hold is recorded as text or playback that went out ahead of
 * the stop. */
struct reply
{
    const char *command;
    const char *answer;
};

struct peer
{
    int fd;
    const struct reply *replies;
    const char *hold;
    const char *forbidden;
    int holding;
    int answer;
    int held;
    int saw_forbidden;
    char commands[512];
};

static void peer_record(struct peer *peer, const char *command)
{
    strncat(peer->commands, command,
            sizeof(peer->commands) - strlen(peer->commands) - 1);

    if (peer->held && strncmp(command, peer->forbidden,
                              strlen(peer->forbidden)) == 0)
    {
        peer->saw_forbidden = 1;
    }
}

static void peer_hold(struct peer *peer)
{
    int i;

    __atomic_store_n(&peer->holding, 1, __ATOMIC_RELEASE);

    /* 5 s is far beyond what the test needs to issue the stop. */
    for (i = 0; i < 500 && !__atomic_load_n(&peer->answer, __ATOMIC_ACQUIRE); i++)
    {
        hl_usleep(10 * 1000);
    }

    peer->held = 1;
}

static void peer_answer(struct peer *peer, const char *command)
{
    const struct reply *reply;

    if (!peer->held && strcmp(command, peer->hold) == 0)
    {
        peer_hold(peer);
    }

    for (reply = peer->replies; reply->command != NULL; reply++)
    {
        if (strcmp(command, reply->command) == 0)
        {
            write_test_socket(peer->fd, reply->answer, strlen(reply->answer));
            return;
        }
    }
}

/* Reads commands until the rig side closes its socket, so once it has
 * returned the peer has seen everything the send wrote. */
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
    const char *text;
    int send_rc;
    int done;
};

static void *send_text(void *arg)
{
    struct send_run *run = arg;

    run->send_rc = run->rig->caps->send_morse(run->rig, RIG_VFO_CURR, run->text);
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

/*
 * Sends text through the model's send_morse() over the scripted peer,
 * issues rig_stop_morse() while the peer holds its reply, then lets the
 * reply go.  The stop must make the send return without anything the
 * peer counts as forbidden going out.  On a rig with a stop_morse, the
 * stop only marks the send: over the one socket its own command would
 * collide with the send's outstanding exchange, as the rig lock prevents
 * on a real connection.
 */
static void stop_during_a_held_reply(rig_model_t model, const char *text,
                                     struct peer *peer, int stop_rc)
{
    static struct rig_caps caps;
    struct send_run run = { 0 };
    pthread_t peer_thread, send_thread;
    int sockets[2];
    RIG *rig;

    TEST_ASSERT(open_test_connection(sockets) == 0);
    rig = rig_init(model);
    TEST_ASSERT(rig != NULL);
    caps = *rig->caps;

    if (caps.stop_morse != NULL)
    {
        caps.stop_morse = stub_stop_morse;
    }

    rig->caps = &caps;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 3000;
    RIGPORT(rig)->retry = 0;
    /* rig_stop_morse() serves only an open rig; the port is set up by hand. */
    STATE(rig)->comm_state = 1;
    peer->fd = sockets[1];
    TEST_ASSERT(pthread_create(&peer_thread, NULL, run_peer, peer) == 0);

    run.rig = rig;
    run.text = text;
    TEST_ASSERT(pthread_create(&send_thread, NULL, send_text, &run) == 0);
    TEST_ASSERT_(flag_set(&peer->holding), "the peer holds its reply to %s",
                 peer->hold);

    TEST_CHECK(rig_stop_morse(rig, RIG_VFO_CURR) == stop_rc);
    __atomic_store_n(&peer->answer, 1, __ATOMIC_RELEASE);

    TEST_ASSERT_(flag_set(&run.done), "the send returns within 5 s");
    pthread_join(send_thread, NULL);
    TEST_CHECK_(run.send_rc == RIG_OK, "the stopped send returned %d", run.send_rc);

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(peer_thread, NULL);
    close_test_socket(sockets[1]);

    TEST_CHECK_(!peer->saw_forbidden, "nothing starting with %s went out "
                "after the stop", peer->forbidden);
    TEST_MSG("commands: %s", peer->commands);
}

static const struct reply ftx1_replies[] =
{
    { "KS;", "KS020;" },
    { "TX;", "TX0;" },      /* transmitter idle */
    { "ID;", "ID0840;" },
    { NULL, NULL }
};

/* The FTX-1 asks whether TX is idle before it writes the next text. */
static void test_ftx1_stop_during_the_tx_query_prevents_playback(void)
{
    struct peer peer = { 0 };

    peer.replies = ftx1_replies;
    peer.hold = "TX;";
    peer.forbidden = "K";   /* KM writes the memory, KY plays it */
    stop_during_a_held_reply(RIG_MODEL_FTX1, "E", &peer, RIG_OK);
}

static const struct reply kenwood_replies[] =
{
    { "KY;", "KY0;" },      /* room in the keyer buffer */
    { NULL, NULL }
};

/* A Kenwood asks for room in its keyer buffer before each piece of text.
 * The TS-480 has no stop_morse, so the stop reports -RIG_ENAVAIL but must
 * still keep the text from going out. */
static void test_kenwood_stop_during_the_buffer_query_prevents_text(void)
{
    struct peer peer = { 0 };

    peer.replies = kenwood_replies;
    peer.hold = "KY;";
    peer.forbidden = "KY ";
    stop_during_a_held_reply(RIG_MODEL_TS480, "CQ", &peer, -RIG_ENAVAIL);
}

TEST_LIST =
{
    { "ftx1_stop_during_the_tx_query_prevents_playback",
      test_ftx1_stop_during_the_tx_query_prevents_playback },
    { "kenwood_stop_during_the_buffer_query_prevents_text",
      test_kenwood_stop_during_the_buffer_query_prevents_text },
    { NULL, NULL }
};
